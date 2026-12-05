# statsd: things to double-check

Open items from reviewing these experiments and drafting the blog post
("A Comprehensive Introduction to statsd", in the blog repo's `_drafts/`).

Each item says what to check, where, and what would settle it. "Laptop" is
the WSL2 i7 box. "Big box" is the 8-vCPU EPYC-Rome KVM guest that produced
`wakeup_and_buffers.md`.

## 1. Ring: why throughput falls with more producers

`wakeup_and_buffers.md` §9.5 says aggregate ring throughput drops from 40M to
7.4M to 10.6M metrics/s with 1, 2 and 4 unbatched producers, and calls the
cause "not established". A later scratch investigation on the laptop proposed
a cause, but it was never run on the big box. Its harness is in
`/tmp/ringprobe`, which is ephemeral; copy it into the repo before it's lost.
- `probe.c`: the client push loop and server read loop over a copy of
  `ring.h`, with flags `-G` (claim N records per CAS), `-f`, `-P`, `-T` and
  `-W`.
- `ring.h`: a copy of the ring with compile-time switches `RING_ALIGN`,
  `RING_NOFENCE` and `RING_NOCLEAR`.
- `ring_pop.h` / `probe_pop.c`: `MAP_POPULATE` variants.
- `bench.c`: the bare shared-cursor benchmark.
- `teardown.c`: measures ring setup and teardown cost.

The claims, all measured on the laptop and none yet on the big box:

- [ ] **One cache-line transfer per record on `reserve`.** The CAS
  (`ring.h` around line 153) and the seq_cst fence (around line 165) run once
  per record. With 2 or more producers, the line holding `reserve` moves
  between cores on every push. The earlier bare-counter test ruled out CAS
  retries and false sharing, not true sharing of the line, which is why
  fetch-and-add and padding changed nothing.
  - Laptop numbers for 1 / 2 / 4 producers: about 33-36M / 16-20M / 16-20M
    with 1 record per CAS; 98M / 75-85M / 75-82M with 8 records per CAS.
  - To verify: `perf c2c record` on the big box with k=2. The HITM hotspot
    should be the `ring_ctl_t` line holding `reserve`. Also run a `-G 8`
    claim-batching variant there.
- [ ] **The per-record fence hurts when the consumer polls the frontier.**
  Laptop, one producer, spinning consumer: 18M/s with the fence, 82M/s
  without it. Throughput may be bistable: fast when the consumer lags, slow
  when it catches up. That could explain the noisy rounds and the 23M vs 40M
  placement difference.
  - To verify: on the big box, `perf stat -e cycles,instructions` on the
    producer under `-W r` and `-W z`, and a fence-every-N variant.
- [ ] **§9.5's "the consumer is the bottleneck" is contradicted by part E's
  own counters.** Records per `next()` batch were about 60 with one producer
  but 1-40 with 2 or 4, so the consumer was starved. Check
  `results_ring_E.log` and fix §9.5.
- [ ] **The 10x client kernel cycles with 4 producers in §10 S are page
  faults.** The 256 MiB ring never wraps, so every write is a first touch, and
  several processes faulting the same shmem pages wait on each other.
  - Laptop: about 108k faults vs 52.7k, voluntary context switches from 2 to
    about 22k; `MAP_POPULATE` removed it.
  - To verify on the big box: `perf stat -e minor-faults,cs`, and
    `perf record -g -e cycles:k` looking for `shmem_fault` and lock waits.
    Then update §10, which currently guesses this and calls it unchecked.

## 2. Fixes the write-up needs

- [ ] **§9 parts A-F ran on the lap-stamp draft of the protocol**, which isn't
  in git. Part E also logged up to 8x more doorbells than sleeps, so it
  probably predates the doorbell-exchange fix. Re-run part E (at least) with
  the current `ring.h` and replace the table, or label it clearly.
- [ ] **§9.4 says doorbells are within 1-27% of sleeps.** That holds for one
  producer only. With several, doorbells reach 3-8x sleeps. Partly this is
  because `ring_wait` announces sleep (`ring.h` around line 222) even when a
  record is only mid-write. Fix the claim, and consider spinning briefly while
  `reserve > tail` before announcing.
- [ ] **§10 S's per-metric ring costs include setup and teardown:** the 256
  MiB `fallocate`, all first-touch faults, close and unlink. Server "kernel
  cycles per metric" there is mostly not transport cost. Subtract it, or say
  so.
- [ ] **Part E used threads (`client -c k`); §10 S used separate processes
  (`run_cpu.sh`).** Each client thread also calls `ring_open`
  (`ingest_ring.h` around line 35), so each thread has its own double
  mapping. State this in §9.5 and §10.
- [ ] **Throughput is timed with a 10 ms poll** (`server.c` around lines 269
  and 292) on runs of 120-250 ms, about +/-8%. Use longer runs or precise
  timestamps for the unpaced tests.
- [ ] **Minor:** `ring_release` reloads the shared `tail` when the consumer
  could keep its own copy.
- [ ] **§1 of `wakeup_and_buffers.md` says 222 was "inferred, not counted
  directly", and §3.3 calls ~90 packed datagrams an unmeasured estimate.**
  Both were counted directly in `results_8vcpu/fill_capacity.txt` and
  `results_2vcpu/` (222 and 93). Cite those.
- [ ] **`Readme.md` §7 says 6.8-6.10 silently accept UDS `SO_REUSEPORT`.**
  Ubuntu's 6.8 rejects it (both KVM reports). Qualify it as upstream only.
- [ ] **Kernel version for the big box:** `results_8vcpu/` says 6.8.0-138,
  while `wakeup_and_buffers.md` §2 says 6.8.0-151. Same VM after an upgrade?
  Say so.

## 3. Unexplained results

- [ ] The tokio multi-thread reader loses the most of the sleeping receivers
  (E4, layout U; E5).
- [ ] Stalls of 1 ms or more are about 10x more frequent with packed
  datagrams (E4). The untested guess is that the vCPU idles longer between
  datagrams.
- [ ] Single-socket UDP capacity: laptop ~1.7M datagrams/s vs big box ~1.0M.
- [ ] Ring single-producer placement: 23M (client on CPU 1) vs 40M (CPU 4).
  Check `lscpu -e` and host vCPU pinning; CPU 1 may share a core with CPU 0.
- [ ] The genoa box's `schedstat` said "runnable, waiting" for 16 of 17
  stalls, but the big box's ftrace showed the CPU idle. Why did `schedstat`
  count run-queue wait?

## 4. Not tested yet

- [ ] Bare metal. Everything so far is on VMs, and the central stall result
  is at least partly a virtualization effect.
- [ ] Guest `idle=poll`, `cpuidle-haltpoll`, host `halt_poll_ns`.
- [ ] A slow downstream (the Agent's blocking hand-off channel, Vector's
  inline `send_batch`).
- [ ] UDS under realistic Kubernetes settings (qlen 512, 8 KiB datagrams,
  many client processes).
- [ ] The real Datadog Agent and Vector binaries instead of stand-ins.
- [ ] Off-loopback reuseport throughput.

## 5. Blog post dependencies

- [ ] The post links plots and code on `main`
  (`statsd/results_scaling.png`, `statsd/results_ring_size.png`, `statsd/`).
  Merge `statsd-experiments` before publishing.
- [ ] Claims in the post that weren't measured here (statsd's history, Etsy
  and Datadog defaults, other sinks, Datadog docs, CFS period, kernel
  details) are being fact-checked. The results go in the blog repo at
  `writing-style-analysis/statsd-fact-check.md`.
- [ ] Decide which explanation the post gives for the multi-producer ring
  slowdown once item 1 is settled.
