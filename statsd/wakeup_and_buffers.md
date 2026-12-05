# Why a statsd server loses UDP datagrams: wakeup latency, receive APIs and buffer size

This document describes a set of experiments on one question: **when a statsd-style UDP server is receiving about 150,000 metrics per second on an otherwise idle machine, why does it lose datagrams, and what makes the loss go away?** It records exactly how each experiment was set up so that it can be repeated or cited. Results are in the section for each experiment. Raw outputs are in the `results_*` directories and `results_*.log` files next to this file.

Everything here was run on the 8-vCPU KVM guest described in section 2. Section 7 lists what was **not** tested.

## 1. Summary of findings

Terms used below (full definitions in section 3.3): a **stall** is a gap of at least 1 ms between two consecutive reads by the receiver; **loss** is metrics sent but never received; **U, B, D, X** are the four datagram/buffer layouts defined in section 3.1.

1. Loss is consistent with the receiving thread not reading the socket for longer than the socket buffer can absorb (loss and stalls occur together and a bigger buffer removes the loss; the cause of the stalls is a separate question). With one metric per datagram and the default buffer, the buffer holds about 222 datagrams, which is about 1.5 ms of traffic at 150k datagrams/s. (222 was inferred in earlier work, `next_steps.md`, from the fit `lost ≈ stall length × rate − 222` across observed stalls, not counted directly; 212992 bytes / 222 is about 960 bytes charged per small datagram, much more than its roughly 55-byte payload, because the kernel charges the whole buffer allocation, not the payload.)
2. In the one stall captured with ftrace (experiment E1), the server's CPU was **idle** for 1.56 ms. No guest task ran on it. That is consistent with the wakeup arriving late, either because the host was slow to wake the halted virtual CPU or because the host had descheduled it. The guest cannot tell these apart, and neither can be confirmed without host-side data. This is a single example, and the earlier belief that the server was runnable but waiting for a CPU is not supported by this trace.
3. Every receive mechanism that sleeps in the kernel (blocking `recv`, `poll`, `select`, `epoll`, Go's `ReadFrom`, Rust tokio's `recv_from`) lost data in the default setup. Receivers that spin (never sleep) lost data in far fewer trials (1 of 10 in E2 and E3; 2 of 6 in the U config of E4), but not none, so spinning reduces loss and does not eliminate it (E2, E3).
4. Packing metrics into larger datagrams, as real DogStatsD clients do, or using a large `SO_RCVBUF`, gave zero loss in every B, D and X cell of E4 (6 trials each, so this bounds the loss rate only loosely: zero losses in 6 trials is consistent with a true per-trial loss rate up to about 40%). Stalls of 1 ms or more were still present, and were about 10 times more frequent when datagrams were packed.
5. Loss falls steeply as `SO_RCVBUF` grows (E5): for one metric per datagram it reached zero loss in every trial at a requested 256 KiB and above for the C and Rust receivers, and at 512 KiB and above for Go (the kernel doubles the requested size); for packed datagrams, at 32 KiB. Receiver CPU did not change with buffer size.
6. A shared-file ring transport (sections 8, 9 and 10; many producers, one consumer) lost nothing with a ring of 32 KiB or more at 150k metrics/s, where UDP needed a 512 KiB effective buffer (one metric per datagram) or 64 KiB (packed). Unpaced with one producer it moved 23 to 64 million metrics/s against 0.36 million (one metric per datagram) and 6.8 million (packed) for blocking UDP, with less receiver CPU. With 4 producers sending unpaced, the ring delivered everything while UDP delivered 57% to 83% of what was sent. The ring does **not** remove the wakeup delay when the server sleeps (maximum latency was still about 3.5 ms); it only stops the delay from costing data.

## 2. Environment

| Item | Value |
|---|---|
| Machine | KVM guest, 8 vCPUs, AMD EPYC-Rome, 1 thread per core, `clocksource=kvm-clock` |
| Kernel | Linux 6.8.0-151-generic (Ubuntu 24.04), no `isolcpus`, no `nohz_full`; guest idle driver is `none` (a plain HLT when idle) |
| Compilers | gcc 13.3 `-O2`, Go 1.22.2, Rust 1.75.0 with tokio 1.38.2 |
| Network | loopback only (`127.0.0.1:8125`), MTU 65536 |
| Network defaults | `net.core.rmem_default = rmem_max = 212992`; `net.unix.max_dgram_qlen = 512` |
| Privileges | root, used for ftrace and for raising `net.core.rmem_max` |
| Not known | host CPU model, how the host pins or overcommits vCPUs, host `halt_poll_ns`. Steal time in `/proc/stat` reads 0, but KVM guests often don't report it. |

Client and receiver always run on different CPUs: the client on CPU 1 and the receiver on CPU 3 unless stated otherwise. Nothing else was deliberately run during a test, but the machine was also running the agent session that drove the tests (earlier work found no measurable effect from it; see `next_steps.md`).

## 3. Tools

All tools are in this directory. Build the C tools with `./build.sh`.

### 3.1 Client: `client.c`

Sends statsd lines of about 60 bytes (`web.request.count:1|c|#env:...`) over a connected UDP socket from one thread. Flags used here:

* `-r 150000` paces to 150,000 **metrics** per second by busy-waiting until each send is due. This means the client always uses a full CPU, so client CPU numbers in this document mostly measure the pacer spinning and say nothing about the cost of sending.
* `-n 3000000` sends 3 million metrics (20 s at that rate).
* `-b 1432` packs tagged metrics into datagrams of up to 1432 bytes (a datagram is filled until the next metric would not fit), which is what DogStatsD clients do over UDP. A tagged metric is about 53 bytes, so about 27 fit in one datagram; the client reported 22,089 datagrams for 600,000 metrics, or about 5,500 datagrams/s at 150k metrics/s. Without `-b` there is one metric per datagram, 150,000 datagrams/s.
* `-Q` tags every metric as `web.request.count:1|c|#s:<thread>,q:<sequence>,t:<send time ns>`. The sequence number lets the receiver find missing metrics. Each metric carries its own tag, including when several share a datagram.
* `-C 1` pins the client to CPU 1.

Tagging costs client CPU. At 250k metrics/s the tagging made the client fall behind, so all tests here use 150k/s.

**Layouts used in the experiments.** U = one metric per datagram, kernel default receive buffer (212992 bytes). B = packed datagrams (`-b 1432`), default buffer. D = packed, 26214400-byte buffer. X = one metric per datagram, 26214400-byte buffer. E1-E3 use U only.

**Example command lines** (E4, config D, receiver `c_recv`; run from this directory as root, with `echo 26214400 > /proc/sys/net/core/rmem_max` beforehand):

```
./server -C 3 -i 300 -m -W r -s 26214400 -Q out.loss > out.srv &
sleep 0.4
./client -C 1 -r 150000 -n 3000000 -b 1432 -Q > out.cli
wait
```

Go: `RCVBUF=26214400 taskset -c 3 readers/go_reader`. Rust multi-thread: `MT=1 RCVBUF=26214400 taskset -c 0,2-7 readers/rust_mt_reader`. Build the Go reader with `cd readers/go && go build -o ../go_reader .` and the Rust readers with `cd readers/rust && cargo build --release` (copy `target/release/tokio_reader` to `readers/rust_reader` or `readers/rust_mt_reader`; the same binary serves both, `MT=1` selects the runtime). Server flags: `-C` pin to CPU, `-i ms` exit after that many ms without traffic, `-m` count metrics, `-W` wait mechanism, `-P` spin, `-s` SO_RCVBUF in bytes, `-Q file` write loss to file (and `file.stalls`).

### 3.2 Receivers

| Name in the results | What it is | How it waits for data |
|---|---|---|
| `c_recv` | `server.c` default | blocking `recvmsg` |
| `c_poll` | `server -W p` | `poll`, then non-blocking `recvmsg`, repeated per datagram |
| `c_select` | `server -W s` | `select`, then non-blocking `recvmsg`, repeated per datagram |
| `c_epoll_lt` | `server -W e` | level-triggered `epoll_wait` before every read |
| `c_epoll_lt_drain` | `server -W d` | level-triggered `epoll`; reads until `EAGAIN`, then waits |
| `c_epoll_et` | `server -W E` | edge-triggered `epoll`; reads until `EAGAIN`, then waits (the pattern Go and tokio use) |
| `c_epoll_spin` | `server -W z` | `epoll_wait` with timeout 0 in a loop (never sleeps) |
| `c_nb_spin` | `server -P` | non-blocking `recvmsg` in a loop (never sleeps) |
| `go_readfrom` | `readers/go/main.go` | one goroutine calling `conn.ReadFrom` in a loop, pinned with `taskset -c 3`. Mimics the Datadog agent's UDP listener. |
| `go_unpinned` | same program | allowed on CPUs 0 and 2-7 |
| `rust_tokio` | `readers/rust/src/main.rs` | tokio `UdpSocket::recv_from` on a current-thread runtime, pinned to CPU 3. Mimics Vector's `UdpFramed` loop. |
| `rust_mt` | same program with `MT=1` | tokio multi-thread runtime (one worker per CPU), allowed on CPUs 0 and 2-7. Closer to Vector's real runtime. |

All C modes pin to CPU 3 with `-C 3`, exit after 300 ms with no traffic (`-i 300`), and count metrics (`-m`). Each receiver reads one datagram per system call (no `recvmmsg`). Each does the same work per datagram: parse the tag, update sequence tracking, count lines. The Go and Rust programs are **stand-ins** written to match the receive loops found in the source of the Datadog agent and Vector. They are not the real programs. They have no downstream queue, parsing workers or aggregation.

### 3.3 What is measured

* **Loss (`lost`)**: the number of metrics whose sequence numbers were skipped, as seen by the receiver. For the C server this agreed exactly with the kernel's drop counter (`SK_MEMINFO_DROPS`, `RcvbufErrors`) in earlier checks (197 against 197). Loss at the very end of a run is not seen this way, because no later sequence number arrives to expose the gap.
* **Stall (`stalls_ge_1ms`)** (the receiver's own view, not a measurement of the host): the number of times two consecutive receives were at least 1 ms apart. For the C server this is computed from its `.stalls` file (which logs every gap over 200 µs) filtered to at least 1 ms; for Go and Rust the reader counts gaps of at least 1 ms directly. The gap is measured from the end of one read to the end of the next. In packed configurations the natural gap between datagrams is about 180 µs, so a 1 ms gap means about 5 missed datagrams there, against 150 in the U layout; stall counts are therefore not directly comparable across layouts.
* **Buffer capacity in time**: at 150k datagrams/s, 222 datagrams last 1.5 ms. For the packed layout I estimated about 90 datagrams (212992 bytes divided by an assumed charge of about 2.3 KB per 1.4 KB datagram) or about 16 ms at 5,500 datagrams/s; the 2.3 KB charge was **not measured**, so treat it as an estimate. The scaling results in E5 let you check it.
* **CPU (`srv_cpu_s`, `cli_cpu_s`)**: user plus system CPU seconds of the receiver and the client process, from `/usr/bin/time`, over the whole trial including startup and the 300 ms idle tail. Only recorded in E5. A spinning receiver shows about 100%.
* `recv` means `recvmsg` throughout. A **trial** is one 20 s run of the client against one receiver. A **round** is one trial of every receiver/configuration combination in the experiment, so "10 rounds" means 10 trials per cell. Within a round, configurations are interleaved so slow drift in the machine affects all of them alike.

### 3.4 Scripts

| Script | Used for |
|---|---|
| `debug/run_trace.sh` | E1 |
| `debug/run_poll.sh` | E2 |
| `debug/run_modes.sh` | E3 |
| `debug/run_matrix.sh` | E4 |
| `debug/run_scaling.sh` | E5 |
| `debug/little.py` | section 6b |
| `debug/run_ring.sh` (parts A, B, C, E, F), `debug/run_ring_spin.sh`, `debug/ring_summary.py`, `debug/plot_ring.py` | section 9 |

## 4. How Datadog and Vector receive statsd (from their source)

Read from the source on GitHub (datadog-agent `main` at commit `4e1d2de`, vector `master`) and from the Datadog documentation. I did not run either program.

* **Datadog agent.** Listens on UDP 8125 with one socket and one goroutine calling `ReadFrom` once per datagram (`comp/dogstatsd/listeners/udp.go`). No `recvmmsg`, no `SO_REUSEPORT`, no pinning. Read buffer 8192 bytes. `SO_RCVBUF` is set only if `dogstatsd_so_rcvbuf` is nonzero (default 0, so the OS default applies). The reader packs datagrams into packets and hands them to workers through a channel (default 1024 entries of 32 packets) using a **blocking send**, so a slow worker stops the reader and the kernel then drops. Kubernetes deployments default to a Unix datagram socket, not UDP.
* **Datadog documentation (high-throughput page).** Recommends `net.core.rmem_max` and `dogstatsd_so_rcvbuf` of 26214400 (25 MiB) for UDP; 4194304 for UDS together with `net.unix.max_dgram_qlen` of at least 512; clients buffering metrics into datagrams of about 1432 bytes (UDP) or 8192 bytes (UDS).
* **Vector.** The statsd source wraps a tokio `UdpSocket` in `UdpFramed` and calls `recv_from` once per datagram, then `send_batch(...).await` inline in the same loop, so downstream backpressure also stops the reads. `receive_buffer_bytes` defaults to unset. The runtime is multi-threaded.

## 5. Experiments

Unless stated otherwise: client `-C 1 -r 150000 -n 3000000`, receiver on CPU 3, 20 s of traffic per trial.

### E1. What was the server doing during a stall? (ftrace)

**Question.** Earlier work (`next_steps.md`) found that stalls coincided with the server thread being "runnable but not running". What actually ran on the server's CPU?

**Setup.** `debug/run_trace.sh results_trace 30`. ftrace events enabled: `sched_switch`, `sched_wakeup`, `sched_migrate_task`, `irq_handler_entry`, `softirq_entry/exit`, `hrtimer_expire_entry`, `ipi_entry` (the IPI event does not exist in this guest, so it was not recorded). The server (`TRACE_STALL_US=1000`) writes a marker to `trace_marker` and sets `tracing_on=0` at its first receive gap of at least 1 ms, so the trace ends at the stall. Trials repeat until one stall is captured (it took 2 trials; trial 1 had none). Layout U. Because tracing stops at the first stall, only one stall per trial can be captured.

**Result.** Captured on trial 2: a gap of 1.597 ms. The saved window is `results_trace/stall.2.window.trace`. In that window CPU 3 ran the idle task from 91.142252 to 91.143816 (1.56 ms), with no other task, interrupt or softirq on it. During the same time CPU 1 (the client) kept delivering packets, with a NET_RX softirq every few microseconds. The server's wakeup was then recorded on CPU 3 in hardirq context (flags `dNh2`), followed within 8 µs by the periodic tick timer on CPU 3. The marker the server wrote for this stall says 1.597 ms; the 1.564 ms idle interval is measured between trace events, the rest being time between the server's last read and its sleep, and between waking and returning from the read.

**Interpretation and limits.** This is one stall. It shows the guest CPU was idle while the client kept sending, so the delay is not a guest scheduling problem. It does **not** separate (a) a wake-up IPI that was delivered late, (b) an IPI that was only noticed at the next timer tick, and (c) the host descheduling the vCPU. The IPI tracepoint is not available in this guest, which removes the observation that would separate (a) from (b). Separating (c) needs host-side data. The earlier "runnable but waiting" finding came from the server's `schedstat` run-queue counter, which this trace does not support; I did not work out why the counter showed it.

### E2. Blocking versus busy-poll (`results_poll.log`)

**Setup.** `debug/run_poll.sh 10`. Layout U. 10 rounds, each running `c_recv` then `c_nb_spin`. (`c_recv` was called "block" and `c_nb_spin` "poll" in `results_poll.log`.)

**Result.**

| Receiver | Trials with loss (of 10) | Stalls of 1 ms or more |
|---|---|---|
| `c_recv` | 9 (up to 487 lost) | 25 |
| `c_nb_spin` | 1 (27 lost) | 0 |

The one `c_nb_spin` loss happened with no stall of 1 ms or more, which the stall-only explanation does not account for (a shorter stall, or a burst of arrivals from the client's pacer catching up, could do it; not investigated). The `c_recv` row here (9 of 10 trials) differs from the `c_recv` row of E3 (7 of 10) for the same configuration: that is run-to-run variation, and it gives a sense of how noisy 10 trials are.

### E3. Which wait mechanism? (`results_modes.log`)

**Setup.** `debug/run_modes.sh 10`. Layout U, 10 rounds, all receivers in section 3.2 except `rust_mt`. Table cells are totals over the 10 trials.

**Result.**

| Receiver | Trials with loss (of 10) | Metrics lost | Stalls of 1 ms or more |
|---|---|---|---|
| `c_recv` | 7 | 1952 | 21 |
| `c_poll` | 5 | 941 | 7 |
| `c_select` | 5 | 1315 | 12 |
| `c_epoll_lt` | 6 | 1850 | 13 |
| `c_epoll_lt_drain` | 6 | 1105 | 15 |
| `c_epoll_et` | 6 | 838 | 15 |
| `go_readfrom` | 5 | 1156 | 7 |
| `go_unpinned` | 9 | 2527 | 31 |
| `rust_tokio` | 5 | 501 | 17 |
| `c_epoll_spin` | 0 | 0 | 0 |
| `c_nb_spin` | 1 | 37 | 1 |

**Reading.** Every receiver that sleeps lost data in at least 5 of 10 trials. Loss is bursty (some trials lose nothing, a few lose hundreds), so differences among the sleeping modes are within noise at 10 trials (compare E2 against E3 for `c_recv`). The spinning receivers lost data in 0 and 1 of 10 trials, which is a clear but small-sample contrast.

### E4. Deployment-like settings (`results_matrix.log`, `results_matrix_rust.log`)

**Question.** Do the losses persist when the client and server are set up the way the Datadog documentation recommends?

**Setup.** `debug/run_matrix.sh 6` (the Rust rows come from a second invocation of the same script with `MODES="rust_tokio rust_mt"`, logged in `results_matrix_rust.log`; all other rows are from `results_matrix.log`). Table cells are totals over the 6 trials. Four configurations:

| Config | Datagram contents | Receive buffer |
|---|---|---|
| U | one metric (about 60 B) | kernel default, 212992 |
| B | up to 1432 B, about 24 metrics | kernel default, 212992 |
| D | up to 1432 B | 26214400 requested via `SO_RCVBUF`, with `net.core.rmem_max` raised to 26214400 for the run and restored afterwards |
| X | one metric | 26214400, as in D |

The first Rust runs in this experiment were invalid because an empty buffer argument crashed the reader; the `rust_tokio` rows (and the `rust_mt` row) in the table are the re-runs. One early trial may also have overlapped a Rust compile on the same machine. Receivers: `c_recv`, `c_epoll_et`, `go_readfrom`, `go_unpinned`, `rust_tokio`, `rust_mt`, `c_nb_spin`.

**Result.** Cells are trials with loss (of 6) / metrics lost / stalls of 1 ms or more.

| Receiver | U | B | D | X |
|---|---|---|---|---|
| `c_recv` | 5 / 1886 / 17 | 0 / 0 / 111 | 0 / 0 / 78 | 0 / 0 / 17 |
| `c_epoll_et` | 4 / 1181 / 8 | 0 / 0 / 80 | 0 / 0 / 70 | 0 / 0 / 10 |
| `go_readfrom` | 5 / 1738 / 13 | 0 / 0 / 62 | 0 / 0 / 70 | 0 / 0 / 2 |
| `go_unpinned` | 5 / 1736 / 13 | 0 / 0 / 70 | 0 / 0 / 56 | 0 / 0 / 12 |
| `rust_tokio` | 2 / 323 / 6 | 0 / 0 / 78 | 0 / 0 / 73 | 0 / 0 / 7 |
| `rust_mt` | 6 / 6001 / 42 | 0 / 0 / 83 | 0 / 0 / 78 | 0 / 0 / 51 |
| `c_nb_spin` | 2 / 427 / 3 | 0 / 0 / 0 | 0 / 0 / 0 | 0 / 0 / 1 |

**Reading.** In these trials either packing or a big buffer gave zero loss. (`go_readfrom` and `go_unpinned` U totals of 1738 and 1736 look like a copy error but are a coincidence; per-trial values differ, see the log.) `rust_mt` in layout U lost about 1000 metrics per trial, the worst of the sleeping receivers; I did not find out why. With packing the longest stall seen was 4.6 ms, and a buffer of about 90 packed datagrams covers about 16 ms at 5,500 datagrams/s. Stall counts are higher under packing (62-111 against 2-17), but see the caveat in section 3.3 on comparing layouts. A guess is that the vCPU idles longer between datagrams, giving the host more chance to delay it; this was not tested.

### E5. Loss against receive-buffer size

**Question.** If the main protection is a big buffer, how big does it need to be? How does loss fall as `SO_RCVBUF` grows?

**Setup.** `debug/run_scaling.sh 3`. For each of two datagram layouts (U and B from E4), three receivers (`c_recv`, `go_readfrom`, `rust_mt`) and 15 buffer sizes (powers of two from 2048 to 33554432 bytes requested), run one 20 s trial; 3 rounds. `net.core.rmem_max` is raised to 64 MiB for the run so that no size is capped, and restored afterwards. The kernel **doubles** the requested value (to allow for bookkeeping overhead), so a request of 4096 gives an effective buffer of 8192 bytes; the C server prints the effective value as `rcvbuf_eff` (observed: a request of 2048 gives 4096). The x-axis in results is the requested size unless stated. Per trial the script also records receiver and client CPU (section 3.3).

**Result.** See section 6. Output columns of `results_scaling.log`: layout, receiver, requested size, round, metrics lost, stalls, receiver CPU seconds, client CPU seconds, effective buffer. Layout is U or B as in section 3.1. A full 3-round run is 270 trials, about 95 minutes.

## 6. E5 results (`results_scaling.log`, plot `results_scaling.png`, made by `debug/plot_scaling.py`)

270 trials, 3 per point. The plot shows each trial as a dot and the mean as a line; zero loss sits on the axis (the y-axis is linear below 10 and logarithmic above). Sizes below are the **requested** `SO_RCVBUF`; the effective buffer is twice that. The default buffer (212992 bytes, not doubled) corresponds to a request of 104 KiB.

![loss versus SO_RCVBUF](results_scaling.png)

**Layout U (one metric per datagram)**: trials with loss (of 3) by requested size.

| Requested size | `c_recv` | `go_readfrom` | `rust_mt` |
|---|---|---|---|
| 2 KiB - 16 KiB | 3 at each size | 3 at each size | 3 at each size |
| 32 KiB, 64 KiB | 3, 3 | 2, 2 | 3, 3 |
| 128 KiB | 2 | 1 | 3 |
| 256 KiB | 0 | 1 (53 lost) | 0 |
| 512 KiB to 32 MiB | 0 | 0 | 0 |

Mean metrics lost per 3,000,000-metric trial at the smallest size (2 KiB): about 11,000 (`c_recv`), 70,000 (Go), 140,000 (tokio multi-thread). At 16 KiB: about 1,200, 500, 4,300. Loss does not fall smoothly: it is noisy trial to trial (for `c_recv` at 16 KiB the three trials lost 2754, 298 and 753).

**Layout B (packed)**:

| Requested size | `c_recv` | `go_readfrom` | `rust_mt` |
|---|---|---|---|
| 2 KiB, 4 KiB, 8 KiB | 3 at each size | 3 at each size | 3 at each size |
| 16 KiB | 3 (158-371 lost) | 3 (52-104 lost) | 2 (up to 235 lost) |
| 32 KiB to 32 MiB | 0 | 0 | 0 |

**Reading.**
* Loss goes to zero at a fairly sharp threshold: about 256 KiB requested (512 KiB effective) for U, about 32 KiB requested (64 KiB effective) for B. Doubling the buffer once or twice around the threshold moves a receiver from losing hundreds of metrics per trial to losing none in 3 trials; above it nothing was lost in any of 3 trials at any of the 8 larger sizes.
* This is consistent with a buffer needing to cover the longest stall: the longest stalls seen were 3-4.6 ms (E4), and a 512 KiB effective buffer holds about 550 single-metric datagrams (about 3.6 ms at 150k/s, using the 960 bytes per datagram estimate). It is not a test of that explanation.
* The size needed for B is 8 times smaller in bytes than for U, even though both carry the same 150k metrics/s. With about 5,500 datagrams/s, a 64 KiB effective buffer would hold a stall of several ms only if each packed datagram is charged about 2 KB, so this agrees with the estimate in section 3.3 but does not measure it.
* The sleeping receivers' ordering at small sizes (tokio multi-thread worst, Go and C better) agrees with E3 and E4 for U. In B the three receivers are alike.
* **Receiver CPU (user plus system, whole trial):** it does not depend on buffer size. Per 20 s trial: U: `c_recv` about 7.5 s, Go about 12 s, tokio multi-thread about 17.5 s (summed over threads). B: about 2.5 s, 3.6 s and 3.6 s. So packing cuts receiver CPU by roughly 3x (C) to 5x (tokio) at the same metric rate. These are single-process totals including start-up and a 300 ms idle tail; they were not corrected for the machine's other activity. Client CPU was 19.99-20.0 s in every trial because its pacer spins, so it is uninformative.
* 3 trials per point and bursty loss mean the transition region is poorly resolved; the exact threshold could move by a factor of 2 with more trials.

## 6b. Little's-law check (`debug/little.py`, plot `results_little.png`)

**Idea.** If the reader is stopped for time S while datagrams arrive at rate λ, the queue grows by λ·S, so a buffer holding C datagrams overflows by max(0, λ·S − C). This is the peak-occupancy (fluid-queue) form of Little's law, not the average-occupancy form: loss is decided by the tail of the stall distribution, not by the mean queue length.

**Method.** One case only: `c_recv`, layout U, from the E5 data. Take every receive gap over 200 µs from the `.stalls` files of all trials with at least 16 KiB requested (36 trials, 902 gaps; smaller buffers are excluded because they hold under 200 µs of traffic, so overflow would distort the recorded gaps). Pooling lossy and lossless trials avoids using only the quiet ones. For each requested buffer size, predicted loss per trial = (sum over gaps of max(0, gap × 150,000/s − C)) / 36, where C = (2 × requested size) / 959 bytes. The 959 bytes per datagram is 212992 / 222 from earlier work (`next_steps.md`) and was **not** fitted to the E5 data. Observed loss is the E5 mean of 3 trials.

![predicted and observed loss](results_little.png)

**Result.**

| Requested size | Predicted lost per trial | Observed mean (3 trials) |
|---|---|---|
| 2 KiB | 1941 | 11369 |
| 4 KiB | 1834 | 3391 |
| 8 KiB | 1620 | 1816 |
| 16 KiB | 1201 | 1268 |
| 32 KiB | 730 | 1114 |
| 64 KiB | 351 | 763 |
| 128 KiB | 108 | 131 |
| 256 KiB and above | 0 | 0 |

**Reading.**
* From 8 KiB to 128 KiB the prediction is within a factor of about 2 of the observed mean, and tracks the shape, including the drop to zero. The longest gap in the pool was 3.52 ms, which is 528 datagrams at 150k/s; a 256 KiB request holds about 546, so the model predicts zero loss from 256 KiB up. The observed zero threshold is the same.
* The prediction **underestimates** observed loss by 1.5-2x from 32 KiB to 64 KiB and by about 6x at 2 KiB. At 2 KiB the buffer holds about 4 datagrams (27 µs), so most of the loss comes from gaps shorter than the 200 µs the server records, which this model cannot see. At 32-64 KiB the shortfall is probably the same effect plus the simplification that each gap is independent: the model ignores that after a stall the reader must drain the queue, and a second stall during the drain finds the buffer already part full. Neither explanation was tested.
* With 3 trials per size and loss that varies by an order of magnitude between trials at the same size (for example 298 to 2754 at 16 KiB), agreement within 2x is about as good as the data can show.
* This is a check on one receiver and one layout. It supports the claim that, for this setup, loss versus buffer size is determined by the distribution of read gaps and the buffer's capacity in datagrams. It says nothing about why the gaps occur (E1) and was not repeated for Go, tokio or the packed layout (for packed datagrams the 959 bytes per datagram would need re-measuring).

## 7. Not tested

* **Slow downstream.** Both programs (per the source) stop reading when their hand-off queue or downstream is full. The experiments here have no such queue, so this second loss mechanism was not exercised.
* **Unix datagram sockets**, which are the default on Kubernetes.
* **Rates other than 150k metrics/s**, more than one client or several sockets.
* **The real Datadog agent and Vector binaries.**
* **Other hosts or host settings.** All results depend on this one KVM host's halt and wakeup behavior. `idle=poll` in the guest was not tried, and nothing was changed on the host.
* **Why stalls are more frequent when datagrams are packed.**
* **The Little's-law check on other receivers and on packed datagrams**, and the bytes charged per packed datagram.
* **Client-side cost.** Client CPU is dominated by the pacer's busy-wait.

## 8. The shared-file ring transport (`ring.h`, `ingest.h`, `ingest_ring.h`)

**Goal.** Take the socket out of the data path. Clients append records to a ring in a file mapped into every process. The server reads them in place. There is no per-message system call on the data path, and the buffer is as large as the file.

**Protocol.** There is one protocol and it is not versioned; the control block starts with the magic number `STDSRNG1` (written last, so an opener never sees a half-built block). A future incompatible change would have to bump it. Earlier drafts of this work had a single-producer layout and a lap-stamped multi-producer layout; their logs are kept as `results_ring_v1_*`, `results_ring/v1.*` and, for the lap-stamp one, the `results_ring_*.log` files listed in section 9 (see the note there).

**Layout.** One file: a 4096-byte control block followed by `size` data bytes (a power of two, at least one page). The control block is a plain struct (`ring_ctl_t`): magic, size, the producers' `reserve` cursor, the consumer's `tail` cursor, the doorbell state, and counters (`dropped`, `sleeps`, `wakes_sent`). Groups written by different parties sit on separate 128-byte-aligned lines.

**Double mapping.** The data area is mapped twice, back to back, into one reserved address range (`mmap` anonymous `PROT_NONE`, then two `MAP_FIXED|MAP_SHARED` mappings of the same file offset), the trick used for `perf_event_open`'s buffer. A record that crosses the end of the ring is contiguous in memory, so neither side has wrap-around code and the server hands out pointers into the ring (zero copy). Because the file has an offset, only the data pages are doubled; the control block is mapped once.

**Records.** Cursors are free-running 64-bit byte counts. A record is `[u64 header][payload][NUL][padding to 8]` with `header = len + 1`, so a committed header is never zero. The data area is zero when nothing is committed there: the file starts zeroed, and **the consumer zeroes each record's bytes before it hands the space back** (clear-on-consume, in `ring_release`, before the release store of `tail`). A zero header at the consumer's position therefore always means "not yet committed", whatever the sizes of the records that used the space before. (An earlier draft stamped each header with a lap number instead of clearing; a review pointed out that with variable-size records a stale header from a previous lap can land exactly where a new header will be and look committed. Clearing is simpler, correct for any sizes, and costs one `memset` of bytes the consumer has just read.)

**Many producers: reserve, fill, commit.** A producer (1) checks that `reserve + need - tail <= size` and claims `[pos, pos+need)` with a compare-and-swap on `reserve`, (2) fills the payload, and (3) stores the header word with release ordering, which is the single store that makes the record visible (a nonzero header, see above). The claim is a compare-and-swap, not the plain atomic add of the "append in pieces" idiom, because on a bounded ring a producer must be able to refuse: an unconditional add on a full ring would hand out a region that nobody may write, and the consumer would wait at it forever. Producers can finish in any order. The consumer reads the header at its own position with acquire ordering and stops at the first zero header even if later ones are committed, so it consumes in reservation order and each producer's records stay in the order that producer wrote them. It returns space to the producers by storing `tail` with release ordering; producers load it with acquire.

**Waking the server.** This is the hard part. The server sleeps on a futex (the shared kind, so it works across processes through the file mapping) whose word is a `doorbell` counter in the control block. The futex is a slow path by construction: the consumer drains everything that is committed before it considers sleeping, and a producer only touches the futex when the consumer has announced that it is about to sleep. The handshake is Dekker-style with sequentially consistent fences: the consumer stores `sleeping = 1`, fences, reads the doorbell, rechecks for a committed record, and only then calls `futex_wait` on the value it read; a producer commits, fences, and if `sleeping` is set it clears the flag with an atomic exchange, increments the doorbell and calls `futex_wake`. At least one side sees the other's store, so a wakeup cannot be lost, and a doorbell change between the consumer's read and its sleep makes the kernel refuse to sleep. The exchange means one producer per sleep episode rings; a producer whose record is not the one the consumer is waiting for may wake it early, and the consumer simply checks and sleeps again. The sleep is capped at 10 ms so the server notices a stop request. Three server wait policies (`-W`): `r` sleep at once, `z` spin forever, `h` spin 50 µs (`-H`) and then sleep.

**Full ring.** `ring_push` never blocks and returns "full". The client either waits for space (backpressure, which makes its pacer fall behind) or, with `-N`, drops the record and counts it in the control block. A client that waits more than 5 s for space exits with an error, because it would otherwise hang if the server died.

**Limits.**
* One consumer. `tail` has no claim protocol; many consumers would claim records with a compare-and-swap on `tail`, and the doorbell would need a count of sleepers instead of one flag.
* No crash recovery. A producer that dies between reserve and commit leaves a hole that the consumer waits at forever, and a dead consumer leaves producers blocked (clients give up after 5 s).
* Trust: every process that can open the file is trusted. The consumer does not validate headers, so a producer that writes a bogus length can make it read outside the record; protection is the file's permissions.
* One `ring_t` handle per producing thread (the handle caches `tail`).
* The server creates the file under a temporary name (`fallocate`d, so a full disk fails at start rather than as `SIGBUS` later) and renames it into place, and removes it when it exits. It must be created by the same user that runs the server later: `fs.protected_regular` makes `open(O_CREAT)` on another user's file in `/dev/shm` fail even for root. This stopped two of my benchmark runs, and the benchmark script now deletes the file before each trial.

**Interface.** `ingest.h` defines `ingest_ops` (server: `open`, `next` returning a batch of messages, `release`, `stats`, `close`) and `egress_ops` (client: `open`, `send`, `give_up`, `close`), with tables to register transports. The server selects one with `-I name:arg` (here `-I ring:/dev/shm/statsd.ring`); `-s` sets the ring size, `-W` the wait policy; the client takes `-I` too, and `-c k` opens k producers on the ring. The server's per-message work (`handle_buf`) is shared with the socket paths. The socket transports remain inline in `server.c` and were not moved behind the interface.

**Tests (`ring_test.c`, all pass).**
* Random-size records through a 4 KiB ring from 1 and from 3 producer threads (300,000 records, about 27,000 wraps), with content, per-producer order, gap-free delivery and trailing-NUL checks, under all three wait policies.
* Drop mode with 3 producers: for each producer the consumer reads exactly the records it was told were accepted, and accepted plus dropped equals attempts.
* Two producer processes through a file.
* Wake latency after 100 ms idle (about 40 to 100 µs across runs), and 20,000 sleep/wake cycles from two producers with random pauses and no lost wakeups (a lost one would cost the 10 ms timeout each).
* Rejection of bad sizes and oversized records.
* A record that exactly fills the ring, twice in a row (second one at a wrapped offset).
* **Sensitivity check:** removing the clearing in `ring_release` makes the suite fail (stale headers read as committed). This was a one-off check on one mutation, not a mutation-testing run.
* End to end, in every benchmark trial the server's metric count matched the clients' sent count. In the size sweep the server's sequence-gap loss equalled the clients' own dropped-metric count in every row (two independent measurements), and the 4-producer paced runs showed zero reordering within each producer's stream.
* Not run: ThreadSanitizer (it does not support fences or the double mapping). x86 only (the ordering has not been reasoned through for weaker memory models beyond the C11 atomics used).

## 9. Ring benchmarks (parts A to F were run with the lap-stamp draft of the protocol, before clear-on-consume and the simplification; the CPU measurements of section 10 use the final code; `debug/run_ring.sh`, `results_ring_{A,B,C,E,F}.log`, summarised by `debug/ring_summary.py`)

Same host, pinning and client as the earlier experiments (client CPU 1 and receiver CPU 3 in parts A to C; clients on CPUs 4 to 7 in E and F). Ring file on `/dev/shm` unless stated; ring 16 MiB unless stated. UDP receivers use the default buffer (`udp_recv`) or 25 MiB (`_25M`). `ring_futex_disk` puts the ring in `/var/tmp` on the root disk. Parts C and E have no `-Q` tagging, so the server does less work per message there.

### 9.1 Parity at 150k metrics/s, 20 s, 4 rounds (part A)

Latency is the server's receive time minus the client's tag time and includes the client's batching delay (up to about 180 µs in the packed layout), so compare rows, not the absolute figure. "Stalls" as in section 3.3. CPU is receiver user plus system seconds per trial (spinning is about 21).

Layout U (one metric per message):

| Receiver | Trials with loss (of 4) | Lost | Stalls >= 1 ms | Latency p50 / p99 (µs) | Max latency (µs) | Receiver CPU (s) |
|---|---|---|---|---|---|---|
| `udp_recv` (default buffer) | 3 | 1323 | 13 | 9 / 32 | 3766 | 7.7 |
| `udp_recv_25M` | 0 | 0 | 3 | 10 / 33 | 3507 | 7.7 |
| `udp_epoll_et_25M` | 0 | 0 | 3 | 10 / 32 | 2827 | 8.4 |
| `udp_spin_25M` | 0 | 0 | 0 | 7 / 16 | 428 | 20.9 |
| `go_25M`, `rust_mt_25M` | 0, 0 | 0, 0 | 7, 35 | not measured | not measured | 11.8, 17.4 |
| `ring_futex` | 0 | 0 | 9 | 9 / 30 | 3496 | 5.7 |
| `ring_futex_disk` | 0 | 0 | 12 | 9 / 31 | 3326 | 5.7 |
| `ring_hybrid` | 0 | 0 | 1 | 7 / 15 | 1984 | 20.4 |
| `ring_spin` | 0 | 0 | 0 | 7 / 13 | 1012 | 20.9 |

Layout B (packed 1432 B): nothing lost by any receiver. Stalls >= 1 ms: `udp_recv` 47, `udp_recv_25M` 67, `ring_futex` 59, `ring_futex_disk` 51, `ring_hybrid` 41, `ring_spin` 0, `udp_spin_25M` 1. Latency p50 about 180 µs for every sleeping receiver and 172 µs for the spinning ones; maximum latency about 4.2 to 4.7 ms for the sleeping ones (`udp_recv` 4184, `ring_futex` 4487) and 633 µs for `ring_spin`. Receiver CPU: about 2.4 to 2.6 s for UDP and `ring_futex`, 8.4 s for `ring_hybrid`, 20.9 s for spinning.

**Reading.** At this rate the ring and a 25 MiB UDP buffer both lose nothing. The ring does not remove the wakeup delay: with a sleeping server its maximum latency (about 3.5 ms in layout U) matches UDP's, and its stall counts are in the same range as UDP's (4 rounds, so differences of a few are noise). Only spinning removes them, at about 21 s of CPU per 20 s trial, a full core. Keeping the ring on the root disk instead of `/dev/shm` made no visible difference in 20 s trials. `ring_hybrid` in layout U never sleeps (messages arrive every 7 µs), so it costs the same CPU as spinning; in layout B (a message every 180 µs, longer than the 50 µs spin) it sleeps and the spin only adds CPU.

### 9.2 Loss against ring size (part B; `results_ring_size.png`)

Client drops on a full ring (`-N`), futex wait, 150k metrics/s, 20 s, 3 rounds. Mean metrics lost per trial (client-reported drops were identical in every row):

| Ring size | 4 KiB | 8 KiB | 16 KiB | 32 KiB to 256 KiB |
|---|---|---|---|---|
| Layout U | 1124 | 753 | 7 | 0 |
| Layout B | 4429 | 1600 | 371 | 0 |

![loss versus buffer bytes, UDP and ring](results_ring_size.png)

**Reading.** Zero loss from 32 KiB in both layouts. That matches the Little's-law estimate: the longest stalls were about 3.5 ms; 150k metrics/s at about 64 bytes per record (55-byte line plus the 8-byte header and padding) is about 9.6 MB/s, so 3.5 ms needs about 34 KB. For UDP the effective buffer needed was 512 KiB (layout U) and 64 KiB (layout B), so the ring needs 16 times fewer bytes in layout U and 2 times fewer in layout B. The reason is the per-message charge: the kernel charges roughly 960 bytes per small datagram, the ring charges 64. Packed datagrams narrow the gap because the 1432-byte payload dominates both. Three trials per size; the 16 KiB point varies by trial (the v1 run lost 147 at 16 KiB in layout U, v2 lost 7).

### 9.3 Unpaced throughput and CPU, one producer (part C)

Client unpaced, 6M metrics, no tagging, 3 rounds. Rate is the server's metrics per second over the traffic window; CPU is whole-trial user plus system seconds. Everything was delivered (delivered fraction 0.9999 to 1.0000; only the default-buffer `udp_recv` ever lost anything, up to about 1,100 metrics in a trial).

| Layout | Receiver | Million metrics/s | Receiver CPU (s) | Client CPU (s) |
|---|---|---|---|---|
| U | `udp_recv` | 0.36 | 8.6 | 16.8 |
| U | `udp_recv_25M` | 0.36 | 8.8 | 16.8 |
| U | `udp_spin_25M` | 0.53 | 12.1 | 11.3 |
| U | `ring_futex` | 23 | 0.57 | 0.27 |
| U | `ring_hybrid` | 37 | 0.47 | 0.16 |
| U | `ring_spin` | 29 | 1.05 | 0.24 |
| B | `udp_recv` | 6.8 | 0.41 | 0.88 |
| B | `udp_recv_25M` | 6.9 | 0.43 | 0.88 |
| B | `udp_spin_25M` | 9.9 | 1.4 | 0.61 |
| B | `ring_futex` | 43 | 0.42 | 0.14 |
| B | `ring_hybrid` | 64 | 0.41 | 0.10 |
| B | `ring_spin` | 47 | 0.93 | 0.12 |

**Reading.** One metric per message: the ring moves 60 to 100 times what blocking UDP does at about one-fifteenth of the receiver CPU, because it avoids two system calls and a copy per message. Packed: 6 to 9 times that of blocking UDP (4 to 6 times a spinning UDP receiver), and client CPU drops from 0.9 s to 0.1 s. These rates are limited by the load generator (building and copying records) as much as by the transports, and in layout B they are memory-copy speeds (60M metrics/s of 60-byte lines is about 3.6 GB/s), so the ratios say the ring is far from the bottleneck and do not give its maximum. The ordering among the three ring wait policies is from 3 trials and I would not rely on it.

**Placement.** The same test with the client on CPU 4 instead of CPU 1 (part E, one producer) gave 40 and 65 million metrics/s for `ring_futex` in layouts U and B against 23 and 43 here, and I did not find out why. Throughput of the unpaced single-producer test is placement-dependent and noisy; treat it as an order of magnitude.

### 9.4 How often is the futex used? (`debug/run_ring_spin.sh`, `results_ring_spin*.log`)

The consumer drains everything that is committed before it considers sleeping, so the futex is a slow path by construction: it is entered only when the consumer has caught up. Whether that is *rare* depends on the arrival pattern. Counts are per message (one message per metric in layout U, about 27 metrics per message in layout B), v2 protocol, futex wait with no spin.

| Case | Messages | Futex sleeps | Doorbell wake calls |
|---|---|---|---|
| U, 150k/s paced (10 s) | 1,500,000 | 619,455 (41%) | 628,306 |
| B, 150k/s paced (10 s) | 56,255 | 56,184 (99.9%) | 56,135 |
| U, unpaced (6M) | 6,000,000 | 1,049 (0.02%) | 1,203 |
| B, unpaced (6M) | 260,870 | 7,284 (2.8%) | 9,275 |

When the producer is much faster than the consumer (unpaced) the slow path is rare. When messages arrive about as fast as the consumer handles them (150k/s in layout U, one message every 7 µs) the consumer keeps catching up and sleeping, so 41% of messages cost a sleep; when they arrive far apart (layout B, 180 µs) every message does. That is what a sleep-when-empty policy does with sparse arrivals.

**A fix made while measuring this.** The first version of the producer rang the doorbell on every publish while the consumer's `sleeping` flag was set, so one sleep episode could cost several `FUTEX_WAKE` calls (2,542,600 doorbells for 1,140,577 sleeps in layout U paced, 85% of messages). The producer now clears the flag with an atomic exchange and rings only if it was set, so there is at most one doorbell per sleep episode (above: doorbells within about 1% to 27% of sleeps; the extra ones are producers that saw the flag while the consumer was still rechecking and did not sleep after all). The plain load in front of the exchange keeps the running-consumer case free of read-modify-writes.

**Spin before sleeping** (`-W h -H us`, 150k/s paced, 10 s, 2 rounds):

| Layout | `-H` (µs) | Sleeps per 1.5M (U) / 56,255 (B) messages, 2 trials | Stalls >= 1 ms (2 trials) | Max latency (µs, 2 trials) | Receiver CPU (s per 10 s) |
|---|---|---|---|---|---|
| U | 0 | 3.7k, 6.3k | 0 | 1054, 288 | about 10.2 |
| U | 10 | 1.1k, 3.6k | 0 | 290, 468 | about 10.3 |
| U | 50 | 67, 67 | 0 | 225, 230 | about 10.3 |
| U | 200 | 73, 49 | 4 | 1844, 145 | about 10.3 |
| B | 0 | 56,238, 56,213 | 6 | 2134, 4141 | about 1.9 |
| B | 50 | 56,199, 56,213 | 5 | 3337, 2738 | about 4.3 |
| B | 200 | 87, 69 | 0 | 412, 509 | about 10.3 |

`-H 0` still spins briefly: the spin loop reads the clock only every 256 iterations, so the minimum spin is about 10 µs, enough to bridge many 7 µs gaps. A spin shorter than the inter-arrival gap buys nothing and costs CPU (layout B at `-H 50`: receiver CPU about 4.3 s against 1.9 s with no spin, still sleeping on every message); a spin longer than the gap keeps the slow path away and mostly removes the stalls, at a full core. In sparse traffic there is no middle setting: it is either a syscall per message or a core. A spin length tuned to the observed inter-arrival gap, or fewer and larger messages, are untested ways around that. (The v1 sweep, `results_ring_v1_spin.log`, had a different shape at `-H 0` because the v1 consumer was slower.)

### 9.5 Many producers (parts E and F)

**E: unpaced, 6M metrics in total across 1, 2 and 4 client threads** (CPUs 4 to 7, server on CPU 3, no tagging, 3 rounds). Cells are millions of metrics per second received, with the fraction of the sent metrics that were delivered in brackets when below 0.999.

| Layout | Producers | `udp_recv` | `udp_recv_25M` | `ring_futex` | `ring_hybrid` |
|---|---|---|---|---|---|
| U | 1 | 0.36 | 0.35 | 40 | 37 |
| U | 2 | 0.87 | 0.85 | 7.4 | 11 |
| U | 4 | 1.23 (0.83) | 1.21 (0.69) | 10.6 | 7.6 |
| B | 1 | 6.4 | 6.7 | 65 | 85 |
| B | 2 | 12.5 (0.994) | 16.0 | 61 | 64 |
| B | 4 | 15.0 (0.57) | 20.3 (0.68) | 64 | 74 |

The ring delivered every metric in every trial (the clients wait for space; they do not drop). UDP, whose senders never wait, lost 17% to 43% of what 4 clients sent, with the 25 MiB buffer as well as the default one.

**Reading.**
* Many producers on the ring work and stay correct (no reordering, no loss, counts match).
* For tiny records, aggregate ring throughput *drops* when going from 1 to 2 producers (40 to 7.4 million metrics/s with `ring_futex`) and recovers only slightly at 4. **The earlier text here said the consumer was the bottleneck; that was wrong for 2 and 4 producers.** The counters of this very part show it: records per `next()` were 59 to 64 with one producer (the server asks for at most 64, so that is the cap: consumer-bound), but only 10 to 39 with two and 14 to 40 with four (`results_ring_E.log`), which means the consumer was waiting for the producers. What the follow-up investigation found (`ringprobe_findings.md`, `ringprobe.c`, `claim.c`, `ringpercpu.c`, `consumer_bench.c`; run on the 8-vCPU guest with 5 interleaved runs per cell) is that the cost is producers sharing one claim cursor:
  * With one shared ring and one CAS per record, throughput is flat at about 7 to 10 million records/s from 2 to 6 producers, whether the producers are threads or separate processes. Fetch-and-add instead of CAS, back-off, `PAUSE`, removing the fence (+10 to 30%) and padding the records changed nothing material.
  * Claiming N records per CAS scales it: 3 records per claim about 23 million, 12 about 45 to 65, 25 about 55 to 90, 50 or more about 80 to 110, and about 100 records (4 KB blocks) 116 to 128 million records/s with 4 to 6 producers. One ring per producer, or per CPU, removes the contention: 8 per-CPU rings reached 158 million records/s with 4 to 6 producer processes once the consumer took 1024 records per visit.
  * The model that fits is hand-off time over burst length. A claim whose cursor line is already in the core's cache costs about 17 cycles; when two cores alternate it costs a cache-line hand-off (about 50 ns on this guest's fast vCPU pairs, 210 to 250 ns on slow ones, and the pairing drifts between runs). A contended cursor with payload writes close to the other producer's writes keeps the threads alternating (runs of about 2 claims; `l2_request_g1.change_to_x` of 0.2 to 0.5 per claim against 0.01 when the writers are 32 lines apart). Why the nearby payload matters is not settled: a bare contended cursor is fast (61M/s), the same neighbouring-line pattern without the cursor is fast, and the guest does not allow switching the hardware prefetchers off to test whether they are involved.
  * The 1 to 2 producer figures here (40 to 7.4 million) came from threads; with separate processes the one-producer figure was 13 million in a harness whose consumer only counts records (the consumer is the limit there), so compare ratios, not absolute values, across the two sets.
  * The ring stays lock-free. For packed messages one claim covers about 27 metrics, which is why 60 to 85 million held in layout B.
* The ring is still 6 to 13 times UDP's throughput at 2 and 4 producers in layout U, and the receiver spends about 0.7 to 1.1 s of CPU where UDP spends 3 to 6 s.
* Client threads share CPUs 4 to 7 with whatever else runs there, and an unpaced multi-producer test measures the load generator as much as the ring.

**F: paced, 150k metrics/s in total from 4 client threads, 20 s, 3 rounds.**

| Layout | Receiver | Trials with loss | Lost | Reordered | Stalls >= 1 ms | Latency p50 / p99 (µs) | Max latency (µs) | Receiver CPU (s) |
|---|---|---|---|---|---|---|---|---|
| U | `udp_recv` | 2 | 3283 | 0 | 23 | 33 / 66 | 4084 | 7.9 |
| U | `udp_recv_25M` | 0 | 0 | 0 | 16 | 33 / 66 | 4104 | 7.4 |
| U | `ring_futex` | 0 | 0 | 0 | 31 | 32 / 61 | 3485 | 5.2 |
| U | `ring_hybrid` | 0 | 0 | 0 | 0 | 27 / 41 | 640 | 20.4 |
| B | `udp_recv` | 0 | 0 | 0 | 70 | 721 / 786 | 4228 | 2.2 |
| B | `udp_recv_25M` | 0 | 0 | 0 | 57 | 721 / 786 | 4165 | 2.4 |
| B | `ring_futex` | 0 | 0 | 0 | 69 | 721 / 754 | 3963 | 2.7 |
| B | `ring_hybrid` | 0 | 0 | 0 | 53 | 721 / 754 | 4139 | 5.9 |

Latency in layout B is about 720 µs because each of the 4 threads fills a 1432-byte datagram at 37,500 metrics/s, which takes about 720 µs. This is client-side batching delay, which the tag includes. As with one producer, the ring and big-buffer UDP lose nothing, the sleeping ring has UDP's tail latency, and only spinning removes the stalls.

### 9.6 Limits of these benchmarks

* Loopback only, one host, the receiver pinned to CPU 3.
* One consumer; no consumer or producer crash handling.
* The ring does not remove the wakeup delay (9.1). Its advantage in the paced case is capacity per byte and no loss, not latency. A latency comparison against a spinning socket would need its own test.
* The server's per-message work (`track`, `sscanf`) is far heavier than a real parser would be in the tagged tests; in parts C and E it is absent.
* Receiver CPU in part A includes the 300 ms idle tail and start-up (section 10 removes that with `-E`).
* Parts E and S of the original runs used 1, 2 and 4 producer threads in one client process (each with its own `ring_open` mapping); separate client processes, which is how a real fleet would look, were repeated afterwards in `ringprobe_findings.md` (producers as forked processes, consumer only counting records) and showed the same pattern.

## 10. CPU cost per metric, client plus server (`debug/run_cpu.sh`, `debug/cpu_summary.py`, `results_cpu_{N,S,F}.log`, `results_cpu_summary.txt`)

**Question.** A shared-memory ring is visible code and the kernel's UDP and UDS paths are not; is the ring more expensive in CPU? Every process, each server and each client instance, ran under `perf stat -e task-clock,user_time,system_time,cycles:u,cycles:k,instructions:u,instructions:k,context-switches`; the table sums all clients, and `-E` makes the server exit as soon as it has counted every metric, so no idle tail is included.

**Scenarios** (3 rounds each, client(s) on CPUs 4 and up, server on CPU 3; layout U is one metric per message, B is packed to 1432 bytes):
* **S, saturation.** 3M metrics, unpaced, split over 1 or 4 client processes. The ring is 256 MiB so a producer never waits for space (a waiting producer would burn CPU that is not transport cost). UDP and UDS use their usual buffers (UDP 25 MiB, with `rmem_max` raised).
* **F, fixed rate.** 150k metrics/s in total for 20 s, over 1 or 4 client processes, with a *sleeping* pacer (`-y`, in bursts of 50 for layout U) because a spinning pacer would burn a core in every transport. Go and Rust (multi-thread) stand-ins for the Datadog and Vector readers are included.
* **N, null transport.** The client alone, sending nowhere, to measure the load generator.

**Accounting caveat (important).** In this VM the time-based numbers (`user_time`, `system_time`, `task-clock`) overcount processes that sleep: a paced client that sent nothing (`-I null`) was charged 1.4 to 2.7 microseconds of system time per metric at 150k/s (the null baseline row of the summary), 0.34 s of rusage, 1.34 s of task-clock and only about 0.1 s of kernel cycles in one check. The likely cause is that timer programming and halt exits are charged to the guest as system time; I did not confirm that. **The hardware cycle counts (`cycles:u`, `cycles:k`) do not include that and are the numbers to use for scenario F.** In scenario S, where processes do not sleep, the time and cycle views agree and the cycle counts are the cleaner ones. The sleeping pacer's own kernel cost (a nanosleep and wake-up per burst) is in every F row and is the same for all transports; it is why even the ring shows several hundred kernel cycles per metric in F.

### S: saturation, cycles per delivered metric (mean of 3; srv = server, cli = all clients; u = user, k = kernel)

| Layout | Producers | Receiver | srv u | srv k | cli u | cli k | **total** | delivered |
|---|---|---|---|---|---|---|---|---|
| U | 1 | `ring_futex` | 69 | 104 | 69 | 60 | **301** | 100% |
| U | 1 | `ring_hybrid` | 78 | 104 | 65 | 54 | **301** | 100% |
| U | 1 | `ring_spin` | 642 | 132 | 66 | 62 | 902 | 100% |
| U | 1 | `udp_recv_25M` | 116 | 2347 | 182 | 6366 | **9010** | 100% |
| U | 1 | `uds_recv` | 130 | 3176 | 111 | 3117 | **6534** | 100% |
| U | 4 | `ring_futex` | 63 | 128 | 107 | 590 | **887** | 100% |
| U | 4 | `ring_hybrid` | 193 | 162 | 101 | 628 | 1084 | 100% |
| U | 4 | `ring_spin` | 840 | 148 | 102 | 399 | 1488 | 100% |
| U | 4 | `udp_recv_25M` | 112 | 2163 | 258 | 8624 | **11157** | 69% |
| U | 4 | `uds_recv` | 137 | 4520 | 145 | 8683 | **13486** | 100% |
| B | 1 | `ring_futex` | 37 | 108 | 31 | 47 | **223** | 100% |
| B | 1 | `ring_hybrid` | 52 | 105 | 32 | 47 | 237 | 100% |
| B | 1 | `ring_spin` | 615 | 107 | 30 | 43 | 795 | 100% |
| B | 1 | `udp_recv_25M` | 26 | 108 | 23 | 352 | **509** | 100% |
| B | 1 | `uds_recv` | 27 | 145 | 21 | 169 | **362** | 100% |
| B | 4 | `ring_futex` | 40 | 131 | 44 | 450 | **665** | 100% |
| B | 4 | `ring_hybrid` | 121 | 151 | 46 | 570 | 887 | 100% |
| B | 4 | `ring_spin` | 781 | 173 | 44 | 519 | 1517 | 100% |
| B | 4 | `udp_recv_25M` | 28 | 126 | 37 | 456 | **648** | 77% |
| B | 4 | `uds_recv` | 27 | 153 | 25 | 217 | **421** | 100% |

(`results_cpu_summary.txt` also has the time-based ns per metric. In S they are in the same range as the cycle counts divided by the clock rate; I did not check the agreement more closely.)

**Reading.**
* With one metric per message the ring costs about 300 cycles per metric end to end, against 6,500 for UDS and 9,000 for UDP: 20 to 30 times less. The difference is almost all kernel cycles (system calls, skb allocation, copies, socket locking) on both the client and the server side, and the ring has essentially none; its user-space cost (about 70 cycles on each side) is the code you can see, and it is small.
* Packed into 1432-byte datagrams the kernel does one send and one receive per 27 metrics, so UDP and UDS get much closer: the ring is about 1.6 to 2.3 times cheaper than UDS and UDP with one producer.
* With four producers the ring's client cost rises about tenfold in kernel cycles (60 to 590 per metric in layout U). **Checked: these are page faults.** `perf stat` on 4 producer threads (each with its own `ring_open` mapping) writing 20 million records into a fresh 256 MiB ring showed about 205 to 217 thousand minor faults and 14 to 15 thousand context switches (several producers faulting the same shared-memory pages wait on each other); with every producer mapping pre-faulted (`MADV_POPULATE_WRITE`) it was 81 faults and 44 context switches, and kernel cycles fell from 2.0 to 2.2 billion to 1.2 billion (the remainder is the pre-fault itself). Each producer mapping faults separately, so pre-faulting only the consumer's mapping does nothing. The ring never wraps in these runs, so every write is a first touch; this is a start-up cost and not transport cost, and it disappears once the ring's pages are mapped. The consumer pays the same on its side: first-touch faults in its own mapping cost about 3 ns per record, nearly half of a single-ring drain (`ringprobe_findings.md`, section "Why", part 4). Even with these faults the ring stays below UDS and UDP.
* The spinning server (`ring_spin`) burns a full core by design and is the expensive row here (600 to 840 user cycles per metric); in a saturation test that merely shows it is polling faster than the producers write. Hybrid (spin 50 µs then sleep) is close to futex at saturation.

### F: 150 k metrics/s, cycles per delivered metric (mean of 3)

| Layout | Producers | Receiver | srv u | srv k | cli u | cli k | **total** |
|---|---|---|---|---|---|---|---|
| U | 1 | `ring_futex` | 140 | 570 | 160 | 634 | **1504** |
| U | 1 | `ring_hybrid` | 3399 | 602 | 177 | 602 | 4780 |
| U | 1 | `ring_spin` | 20882 | 339 | 267 | 606 | 22094 |
| U | 1 | `udp_recv_25M` | 145 | 2587 | 227 | 6534 | **9492** |
| U | 1 | `uds_recv` | 173 | 3029 | 168 | 2883 | **6253** |
| U | 1 | Go reader | 1052 | 2803 | 214 | 8822 | 12891 |
| U | 1 | Rust (multi-thread) | 1639 | 3157 | 223 | 8724 | 13742 |
| U | 4 | `ring_futex` | 142 | 510 | 253 | 886 | **1792** |
| U | 4 | `udp_recv_25M` | 149 | 2898 | 287 | 8535 | 11868 |
| U | 4 | `uds_recv` | 170 | 3370 | 218 | 3677 | 7435 |
| B | 1 | `ring_futex` | 116 | 619 | 109 | 712 | **1557** |
| B | 1 | `ring_hybrid` | 4457 | 592 | 121 | 748 | 5918 |
| B | 1 | `ring_spin` | 21307 | 250 | 137 | 573 | 22267 |
| B | 1 | `udp_recv_25M` | 59 | 598 | 80 | 1171 | 1907 |
| B | 1 | `uds_recv` | 58 | 671 | 75 | 880 | 1685 |
| B | 1 | Go reader | 184 | 860 | 77 | 6367 | 7488 |
| B | 1 | Rust (multi-thread) | 876 | 1180 | 82 | 1228 | 3366 |
| B | 4 | `ring_futex` | 120 | 619 | 249 | 1393 | **2380** |
| B | 4 | `udp_recv_25M` | 53 | 616 | 157 | 2044 | 2870 |
| B | 4 | `uds_recv` | 55 | 713 | 153 | 1512 | 2433 |

(The full table, with 4-producer rows for every receiver, is in `results_cpu_summary.txt`. In F the client rows for the Go and Rust readers use the same UDP client as `udp_recv_25M`; their client cost differs from it by more than I can explain, so read the client column of those two rows with care.)

**Reading.**
* At a fixed, realistic rate the sleeping-server ring is again the cheapest or tied: 1,500 to 1,800 cycles per metric against 6,300 to 9,500 for UDS and UDP with one metric per message. With packed datagrams the three are within about 20% of each other (1,557 ring, 1,685 UDS, 1,907 UDP; 4 producers 2,380 / 2,433 / 2,870): at this rate there is little data per wake-up, and **most of the cost on both sides is the sleep and wake cycle itself** (about 20 to 28 context switches per thousand metrics on each side), which the ring's futex pays too. I measured no case in which the ring cost more than the socket transports; with packed datagrams the difference is small and from 3 trials.
* A server that polls (`ring_spin`, and `ring_hybrid` with a 50 µs spin) spends 5 to 20 thousand cycles per metric at this rate. That buys the zero-stall latency seen in 9.5 and is the price of it; it is a core's worth of CPU (about 1.0 core for spin) and not a cheap default.
* The Go and Rust stand-in readers cost 2 to 4 times the C server, mostly kernel cycles (more system calls per datagram). They are stand-ins written for this work, not the real agents.

**Not measured / limits.** Cycles are not the same as energy or as cache/memory-bandwidth effects. One host, loopback, 3 rounds, no confidence intervals. The null-baseline subtraction (shown in the time-based columns of `results_cpu_summary.txt`) is dominated by the VM accounting artifact described above, so I have not used it for the headline numbers; the cycle tables include the load generator's own (small) cost equally in every row. Clients and server are on different CPUs, so cross-core cache traffic is included; same-core placement was not tested.
