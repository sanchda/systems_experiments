# Why ring throughput falls with more producers: measurements on the 8-vCPU Rome guest

Run 2026-12-05 on the 8-vCPU EPYC-Rome KVM guest (kernel 6.8, root). Tools: `ringprobe.c` (ablation harness over `ring.h`'s layout, built by `build.sh`), `c2c_lat.c` (core-to-core line hand-off latency), `debug/run_ringprobe.sh`, `debug/ringprobe_summary.py`. Raw logs are in `results_ringprobe/`. Producers are threads on CPUs 4-7, each with its own `ring_open`; the consumer spins on CPU 3 and takes at most 64 records per batch, as `server.c` does. Payload 24 bytes (40-byte records), 20M records, 256 MiB ring. `perf c2c` is unavailable here ("memory events not supported"), so the first round of evidence was ablations; the second round (below) adds PMU counters and a private-ring control that remove the sharing outright.

## Result

**Sharing between producers is the cost; it is paid per claim, not per byte, and not by the fence.** (The ablations below show the cost is per claim; "Direct tests" shows it is sharing; "What generalises" at the end narrows it to writers being close together in memory and corrects earlier readings in this file.)

Throughput in Mrecords/s (median of 5; min-max in `results_ringprobe/ablate.log`). `-G n` claims n records per CAS; `-F` drops the per-record fence; `-X` uses fetch-add instead of CAS; `-P` pre-faults every mapping.

| variant | 1 producer | 2 | 4 |
|---|---|---|---|
| base (CAS + fence per record) | 29.9 | 13.0 | 12.7 |
| `-F` no fence | 33.4 | 13.2 | 16.8 |
| `-X` fetch-add | 27.8 | 11.7 | 14.1 |
| `-G 8` | 88.7 | 50.7 | 54.9 |
| `-G 8 -F` | 96.0 | 52.5 | 72.9 |

* The 1 -> 2 producer drop (30 -> 13) reproduces. Fetch-add changes nothing, which agrees with §9.5: this is true sharing of the `reserve` line, not CAS retries.
* Claiming 8 records per CAS recovers 4x at 2 and 4 producers. A `-G` sweep at 2 producers (pre-faulted, `gsweep.log`) goes 10 / 18 / 33 / 69 / 84 / 79 Mrec/s for G = 1 / 2 / 4 / 8 / 16 / 32. Throughput is proportional to records per claim until something else (~80-90M, the 1-producer ceiling) takes over. So the claim has a fixed cost of about 100 ns that the producers serialise on, whatever the number of producers.
* I first read this ~100 ns as one hand-off of the `reserve` line (`c2c_lat`: ~50 ns on a fast vCPU pair, 210-250 ns on a slow one). That is incomplete: see "What generalises".
* False sharing of the *data* lines is not it: with records padded to 64 and 128 bytes, 2-producer throughput stays at 10.4-10.5M (`lsweep.log`).
* The per-record `seq_cst` fence is a minor cost here (+10% at 1 producer, +30% at 4), not the 18M vs 82M seen on the laptop. In this guest the fence only matters once claims are batched (`-G 8 -F`, 4 producers: 55 -> 73).

**Hand-off latency between vCPUs is bimodal and drifts.** `results_ringprobe/c2c_lat*.txt`: pairs are either ~50 ns or ~210-250 ns, and which pairs are slow changes between runs minutes apart (CPU 2 was slow to everyone in two runs, then CPU 4 and 5 in a third). `lscpu` shows 8 separate cores in one socket and nothing about the host's placement, so this looks like the host moving vCPUs between CCXs or sockets. A single ring run can therefore land in either regime. This is a plausible cause of the "23M vs 40M" placement difference: 1-producer throughput on each producer CPU spans 28-90M run to run (`placement.log`), and the same CPU gives both ends. I cannot call it settled; the placement result was not stable enough to attribute to a CPU.

**1-producer throughput is bistable, and the batch size shows which state it is in.** Same command, same CPUs: 60M with 64 records per batch (the consumer is behind, so it reads lines the producer finished with) and 28M with 7 records per batch (the consumer has caught up and is polling the line the producer is writing). This is the bistability the todo guessed at. The fence is not what flips it.

**The §9.5 claim "the consumer is the bottleneck" is wrong for 2 and 4 producers.** Records per `next()` in part E (`results_ring_E.log`, `results_ring/E.U.k*.ring_futex.*.srv`): 59-64 with one producer, 10-39 with 2, 14-40 with 4. The server asks for at most 64 (`MAXV`), so ~60 means saturated at the cap, and the 2/4-producer runs are starved. Consumer-bound at one producer only.

**The 10x client kernel cycles (§10 S) are page faults, confirmed.** 4 producers, 20M records (`perf stat`, threads each with its own mapping):

| | minor faults | context switches | kernel cycles |
|---|---|---|---|
| first touch | ~205-217k | ~14-15k | 2.0-2.2G |
| `-P` (every mapping pre-faulted) | 81 | 44 | 1.2G (the pre-fault itself) |

Pre-faulting also made throughput *worse* (8-11M vs 21-27M) and tripled user cycles: faults throttle the producers, and fewer producers hammering `reserve` means fewer hand-offs lost. A pure `PAUSE` delay after each claim does not reproduce that (throughput fell in proportion to the delay), so it is not simply back-off. Note that a pre-fault in the consumer's mapping alone does nothing: every producer mapping faults separately.

## Direct tests: PMU counters and private rings

**Counters (AMD Zen2 events, which do count inside this KVM guest).** `l2_request_g1.change_to_x` counts stores that must upgrade a line the core holds shared (a hand-off signature). Per record, 5 runs, `debug/run_ringprobe_pmu.sh`, `debug/run_ringprobe_priv.sh`:

| | base 1 prod | base 2 | base 4 | `-G 8` 1 / 2 / 4 | private rings 2 / 4 |
|---|---|---|---|---|---|
| `change_to_x` per record | 0.32-0.37 | 0.43-0.44 | 0.18-0.24 | 0.06 / 0.18 / 0.10 | 0.01 / 0.00 |
| throughput, M rec/s | 30 | 13 | 23-26 | 94 / 65 / 49 | 129 / 97 |

* The counter falls with batched claims (0.37 -> 0.06 at 1 producer) and is ~0 once producers share nothing. It supports "per-claim ownership traffic" but is weak on its own: within a variant it does not track throughput run to run (five 2-producer runs at 12.4-15.2M all show ~0.43), and the 4-producer shared case has *less* traffic per record than 2 producers yet higher throughput.
* `rd_blk_x` (exclusive reads) looked like a signal in the first pass (0.5 -> 1.0 per record from 1 to 2 producers) but is not: it is 1.5 per record with private rings at 4 producers, where throughput is 7x higher. Don't read it as the hand-off count. The "fill from another core's cache" counter (`ls_refills_from_sys.ls_mabresp_lcl_cache`) is bimodal run to run (0.05 or 0.4 per record at the same throughput), so it is not usable either.

**Private rings (`ringprobe -R`).** Each producer gets its own ring file, with its own `reserve`, `tail` and data; one consumer sweeps all rings, 64 records per ring per pass. The producer code is unchanged, so each claim is still a CAS and a fence. Median (min-max) of 5 interleaved runs:

| producers | shared ring | private rings |
|---|---|---|
| 1 | 30.3 (26.5-32.0) | 26.9 (26.0-55.2) |
| 2 | 13.3 (12.3-15.1) | **129 (122-135)** |
| 4 | 22.7 (21.2-27.8) | **97 (95-100)** |

Two producers on private rings deliver 4.3x the single-producer rate: each producer runs at full speed and the consumer sweeps both. At 4 the consumer is the limit (one thread draining 4 rings at about 100M records/s), so that figure is a floor on what the producers can do. The shared 4-producer figure was 12.7M in the first ablation run and 21-28M here under `perf stat`; the shared case is bistable, which is why single numbers shouldn't be quoted.

So with the per-record CAS and fence left in place, removing sharing between producers takes 2 producers from 13M to 129M. The fence, the CAS, the data layout and the page faults are not what limits the shared ring.

**What this does not settle.** `-R` removes all sharing at once: the `reserve` line, the `tail` line (producers re-read it when their cached copy runs out, and the consumer writes it), and the data lines adjacent producers write. The ablations argue against the data lines (padding changed nothing) and for a per-claim cost, and `reserve` is the line every claim touches, so it is the likely culprit, but no run isolates it. A run where producers share only `reserve` and write to private data would. It is a small change if wanted.

## Consequences for the write-up

* §9.5: replace "the consumer is the bottleneck" with the above. State that producers contending on shared ring state cost about 100 ns per claim, that claim batching amortises it, and that one ring per producer removes it (129M vs 13M at 2 producers). Say which line is *probably* `reserve`, and that it was not isolated.
* §10: say the multi-producer kernel cycles are first-touch page faults (and shmem lock waits), measured, and that they are setup cost, not transport cost.
* A claim-batching push (`ring_push_n`), or one ring per producer with a sweeping consumer, would be the fix if tiny records from many producers matter. It is not in `ring.h`.
* Any ring run on this VM should be repeated at least 5 times and report the batch size; a single run can be at either end of a 2x range.

## Not done

* `perf c2c` (not supported here); `perf stat` on the fence variants; real-process (not thread) producers with `-G`; the doorbell/`ring_wait` items; item 3's UDP and tokio entries; re-running part E with the current `ring.h`.
* `ringprobe` has its own copy of the push loop, so a change to `ring_push` has to be mirrored there.
* While building the probe I hit a hazard worth knowing: `ring_next` has no upper bound against `reserve`. A consumer that reads more than one ring-size of records without calling `ring_release` reads uncleared lap-old data as committed records. `server.c` is safe (64 per batch, release after each), but nothing in `ring.h` enforces it.

## What generalises: keep concurrent writers' write frontiers apart

This section was revised after an adversarial review (a second agent tried to break the conclusions and ran its own harness; its numbers are quoted as "reviewer"). My first mechanism here, "a locked CAS waits for prefetcher-defeated store misses", was **refuted** and is gone.

`claim.c` strips the ring away: k threads claim from one shared 64-bit cursor and write a record. Two threads on CPUs 4 and 5, 20M units, 256 MiB buffer, CAS claim. Millions of units per second (`results_ringprobe/claim_slice.log`, `claim_D.log`):

| claim | payload goes to | M units/s |
|---|---|---|
| shared cursor | small private buffer | 61 |
| shared cursor | claimed position in the shared buffer (what a ring does) | **9-14** |
| shared cursor | each thread's own slice, written sequentially | 50 |
| private cursor | claimed position (disjoint slices) | 145 |

**The distance test decides it.** Same claim order, same shared cursor, same CAS; thread 1's writes are just shifted by D cache lines (`claim -d -r 64 -D D`), 6 interleaved runs each, min-max:

| D (lines between the two writers) | 0 | 8 | 32 | 128 | 1024 |
|---|---|---|---|---|---|
| M units/s | 9.5-14.3 | 12.3-29.0 | 55.9-70.9 | 59.7-78.1 | 54.6-76.6 |

The reviewer found the same step (about 10M at D=0, 13-18M at D=8, 50-58M at D>=32 in 12 runs each) with its own harness. So the slowdown is about **how close the two producers' writes are to each other**, with a threshold between 512 B and 2 KB, not about the address pattern, the cursor, or the locked instruction.

What the reviewer's controls rule out, all with its own code:
* Interleaved addresses alone are fast: even/odd slots with no cursor and no atomics ran at 288M/s, and 235M/s with a `lock add` on a private line after every store. So irregular strides and a locked op after stores are not the problem (my earlier hypothesis).
* A pure data dependency on the CAS result costs about 35%, not 5x. Storing to the previous claim's slot is still slow.
* A 1 MiB buffer, hugepages, `prefetchw` ahead of the frontier and non-temporal stores change nothing (non-temporal is worse).
* PMU, 3 runs each: `change_to_x` (store to a line held shared, needs an upgrade) is 0.85-0.90 per record with writers adjacent and 0.09-0.21 with writers 32 lines apart. Far apart, the stores hit lines already held exclusively in the thread's own L2.

**Why the cursor then looks expensive.** The bare-cursor 61M/s control was misleading: it is fast only because one thread keeps the cursor line for bursts of claims (reviewer: mean run of consecutive claims by one thread is 10 with sequential own-slice writes and 1.9 with adjacent writers). When writers are adjacent, each loop iteration is slower, bursts break, and the cursor line then ping-pongs strictly at about 80-165 ns per hand-off (the `c2c_lat` range). Throughput is run length divided by hand-off time. The data show the two moving together; they do not show which causes which.

**Most likely explanation, not proven.** Writers whose targets sit within about 2 KB of each other keep taking ownership of lines the other core already holds or has been handed in shared state, for example by a hardware streamer prefetching ahead of the frontier, which turns each store into an upgrade. Neither of us could disable the prefetchers (the MSRs read 0 in the guest), so prefetcher-induced sharing is a hypothesis; any adjacency effect that fits "within about 2 KB" would fit the data. Consistent with it: batching claims makes each producer write a contiguous run, so writers' frontiers are far apart; per-producer rings are far apart by construction; and in a single-producer ring there is no neighbour.

**Corrections to earlier statements:**
* "Padding doesn't matter, so it isn't false sharing." Weakened. At 64 B the two threads never share a line and it is still slow, so same-line false sharing is ruled out, but proximity is not. Padding to 128 B and above can't be tested with `claim.c`: its `memset` is slow at those sizes regardless of distance (reviewer: 10M at 128 B even with threads 128 MiB apart), so the 128 B result carries no information. The ring-level padding test (`lsweep.log`) is closer to sound but is also limited to a 64 B step.
* "Buffer size doesn't matter" holds (1 MiB and 256 MiB behave the same), but at the 16 KiB end the lines are shared outright, so that point isn't comparable.
* "The cursor alone is cheap" should read "cheap only while one thread monopolises it for bursts".
* `claim.c` had a `strcmp` in the hot loop (now hoisted) and its private-payload control used a 1 MiB buffer, so the 61M row is not like-for-like with the 256 MiB rows; the `-S` row (own slice of the same buffer) is the fair control.

**The rule of thumb this gives.** For a structure where several producers claim slots from a shared cursor and write them directly, throughput depends on how far apart the producers' concurrent writes are, and the atomic is not the main cost. Claim in batches large enough that a producer fills a few KB before the next claim, or give each producer its own region and merge in the consumer. A one-slot-per-claim shared ring packs all producers' writes into the same few cache lines by design, which is the worst case.

**Caveats.** One KVM guest with 4x placement drift; always interleave and look at per-run values (several logs are bimodal at 10M and 25M). 2 threads only; k=4 was not repeated for the proximity result. The reviewer did not apply the D shift inside `ringprobe`, and neither did I; in a real ring the shift cannot be applied without changing the layout, so the ring-level claim rests on the batching and private-ring results. The prefetcher mechanism is a hypothesis.

## Documentation review: Agner Fog and Intel

Sources: Agner Fog, *The microarchitecture of Intel, AMD, and VIA CPUs* (manual 3) and *Instruction tables* (manual 4), agner.org/optimize, section "AMD Zen 2"; Intel *64 and IA-32 Architectures Optimization Reference Manual*, Vol. 2 (356477-051) and the 2016 edition (sections 3.7.3 and on multithreading). The host is a Zen 2 guest, so Agner's Zen 2 numbers apply directly and Intel's prefetcher text is an analogy only. Neither source has a section on cross-core cache-line transfer cost, so the c2c latencies above remain our own measurement.

**Is there a better atomic? Probably not.** Uncontended cost on Zen 2, cycles (Agner, instruction tables): `LOCK ADD`/`LOCK XADD`/`LOCK CMPXCHG` ~17, `XCHG r,m` ~18, `MFENCE` ~78, `SFENCE` 1, `PAUSE` ~65, `PREFETCHW` throughput 0.5. For comparison on Skylake: locked ops 18, `XCHG r,m` 23, `MFENCE` 33.
* CAS, fetch-add and exchange cost the same on Zen 2, which matches the earlier finding that fetch-add instead of CAS changes nothing. Under contention the price is the line transfer, which no choice of atomic avoids.
* The ring's `atomic_thread_fence(seq_cst)` is already cheap: gcc 13 compiles it to `lock orq $0,(%rsp)` (checked in the `ringprobe` disassembly), about 17 cycles, not `MFENCE` at ~78. A compiler or flag that emitted `MFENCE` would make the fence about 4x dearer, which would be worth a build-time check. At ~17 cycles (about 6 ns) per record the fence is consistent with the +10% we measured when removing it.
* The only remaining saving is to merge the commit store and the fence into one `xchg` on the header, one locked op instead of a store plus a locked op. That is at most one ~17-cycle op per record, and no more than the +10-30% the `-F` ablation allowed. I did not build it.
* `PAUSE` at ~65 cycles looked like it could delay a spinning consumer. Tested with `ringprobe -N` (no `PAUSE` in any spin loop), 6 interleaved runs each: 1 producer 27.2 / 27.9 / 54.8 (min / median / max, pause) vs 27.2 / 28.4 / 54.2 (no pause); 2 producers 11.6 / 12.4 / 25.8 vs 11.2 / 14.8 / 26.0. No difference. Not a factor.
* Agner lists non-temporal stores at ~900 cycles latency on Zen 2, which is consistent with the reviewer's finding that non-temporal stores made the shared case worse.

**The prefetcher description in Intel's manual fits the distance threshold.** Vol. 2: the L2 streamer "monitors read requests from the L1 cache ... initiated by load and store operations", detects ascending or descending runs, "can run up to 20 lines ahead of the load request", adjusts how far ahead it goes with the number of outstanding requests, and stays within the same 4K page. The 2016 manual adds that the data prefetch logic "can also be triggered by read for ownership (RFO) operations", and the spatial prefetcher completes each line to a 128-byte pair.
* That predicts a recovery that is gradual, centred near 20 lines, with no cliff. A finer `claim -d -r 64 -D n` sweep (5 interleaved runs each; `results_ringprobe/claim_Dfine.log`) gives, in M units/s, medians: D=4: 11.8, D=8: 20.4, D=12: 23.8, D=16: 24.8, D=20: 40.2, D=24: 64.9, D=28: 54.1, D=32: 56.5, D=48: 71.4. Slow below about 16 lines, a ramp through 20, near full speed from 24. That is the shape the 20-line window predicts. The earlier coarse sweep (8 slow, 32 fast) only looked like a step.
* This fits "stores and RFOs trigger the streamer, which fetches the other thread's upcoming lines in a shared state, and the writer then has to upgrade them" (the `change_to_x` counter at ~0.9 per record with adjacent writers). It is still an analogy: the Intel text describes Intel parts, I read no AMD document for Zen 2's prefetcher, and I could not disable the prefetchers in the guest to test it. The next steps would be the AMD Software Optimization Guide for family 17h (prefetch distance, whether stores train it) and, on hardware where the prefetcher MSRs are writable, switching the streamer off and rerunning the D sweep. If the ramp disappears, the prefetcher is the cause.
* Practical reading: producers' concurrent write regions should be at least about 24 lines (1.5 KB) apart, and since the prefetcher does not cross a 4K page, one page per producer would be a clean choice for a sharded layout.

## Per-CPU rings: first prototype, producers as threads (`ringpercpu.c` at the time, `debug/run_percpu.sh`, `results_ringprobe/percpu.log`)

The design: one ring per CPU; a producer pushes with the real, unmodified `ring_push()` to the ring of the CPU it is on (`sched_getcpu()`, 3.5 ns per call here via rseq in glibc 2.39). The CAS stays, so a thread preempted or migrated between the CPU lookup and the push is still correct. One consumer sweeps all rings, at most 64 records per ring per pass. When idle it sleeps in one `futex_waitv` over every ring's doorbell (Linux 5.16+), with the existing `sleeping`/doorbell protocol unchanged on each ring. Producers are threads, each with its own handle per ring; each record carries (producer, sequence) so the consumer can count reordering. `-n 1` is the shared-ring baseline in the same code. Pinned producers on CPUs 4-7, consumer on CPU 3, 20M records, 5 interleaved runs, M records/s (min / median / max):

| config | producers | M rec/s |
|---|---|---|
| one shared ring | 1 | 12.9 / 13.8 / 29.6 |
| 8 per-CPU rings | 1 | 12.8 / 13.5 / 31.1 |
| one shared ring | 2 | 7.3 / 7.5 / 10.0 |
| 8 per-CPU rings | 2 | 29.6 / **40.5** / 45.7 |
| one shared ring | 4 | 7.8 / 8.7 / 12.8 |
| 8 per-CPU rings | 4 | 59.9 / **94.0** / 164.1 |
| 64 rings (60 always empty) | 4 | 51.0 / 52.8 / 92.8 |
| 256 rings (252 empty) | 4 | 38.8 / 43.8 / 60.6 |
| shared ring, consumer sleeps (futex) | 4 | 6.8 / 9.3 / 13.0 (79k sleeps) |
| 8 per-CPU rings, consumer sleeps (`futex_waitv`) | 4 | 62.3 / 127.8 / 219.1 (no sleeps: always busy) |
| 8 per-CPU rings, consumer sleeps | 1 | 16.7 / 20.4 / 35.8 (56k sleeps, 154k doorbells) |

* **It works and the gain is large**: 5x at 2 producers and 11x at 4, in the real push path. One producer is unchanged (there is nothing to contend). Nothing was lost or hung in any run, and the `futex_waitv` sleep path ran 56-79k sleeps without losing a wakeup. These numbers are lower than `ringprobe`'s because the consumer here also decodes each record, so the one-producer case is consumer-bound at ~13M.
* **Sweeping empty rings costs.** With 4 active rings, going from 8 to 64 rings halves throughput (94 -> 53M) and 256 rings gives 44M. A bitmap of rings with data, set by producers and cleared by the consumer, or a doorbell-per-pass design, would be the fix; one cache-line-wide "some ring is non-empty" word would bring back a shared line, so it needs a measurement before adopting.
* **Reordering is real.** Producers forced to migrate every 1000 records (random CPU, 17k ring changes in a run) delivered 6.8% of records out of order (median of 5): a record pushed later to the new CPU's ring is read before the older backlog on the previous ring. Migrating every 10 and every record shows 0.12% and 0.02%, but there the `sched_setaffinity` call itself throttles the producers to 2M and 0.2M records/s, so the backlogs are short; those two are not a clean measure of the design. In steady state with pinned producers there was no reordering. Anything that needs per-producer order (gauges are last-write-wins) must carry a sequence number or a timestamp and let the consumer discard stale values, or the producers must be pinned.
* Forced migration, shared ring vs per-CPU: 8.8M vs 57M at every 1000 records.

**Not tested:** separate processes as producers (threads here; the rings and doorbells are in shared files, so nothing in the design depends on it, but the page-fault and mapping costs differ); more than 4 producers; the consumer's full per-record work at higher rates; behaviour with CPU hotplug or `cpuset` limits (a container that sees fewer CPUs than the host numbers them by host CPU id, so the ring index needs a cap or a map); dead-producer holes (a hole in one ring blocks that ring, and the dead owner can't be identified, unlike per-thread rings).

## Separate producer processes, and block claims (`ringpercpu.c` rewritten, `debug/run_blocks.sh`, `debug/blocks_summary.py`)

Everything above used producer threads. Producers are now separate forked processes (each opens the ring files itself, as the real client does), and the consumer does no parsing: it walks records with `ring_next`, counts them and releases. 5 interleaved runs per cell, consumer on CPU 3, producers on CPUs 4,5,6,7,0,1; M records/s as median [min-max]. Logs `blocks_A.log`, `blocks_B.log`, `blocks_C.log`, `claim_proc.log`.

### Layouts, processes (A)

| layout | k=1 | k=2 | k=3 | k=4 | k=6 |
|---|---|---|---|---|---|
| one shared ring, claim per record | 12.7 [12.6-33.9] | 7.4 [7.1-20.9] | 8.1 [6.7-11.3] | 9.4 [6.5-9.5] | 9.5 [8.5-11.3] |
| one shared ring, 4 KB blocks | 13.1 [12.5-33.8] | 49.9 [30.0-92.7] | 85.7 [59.4-112.8] | 77.6 [68.5-103.5] | 101.8 [100.4-103.5] |
| 8 per-CPU rings, claim per record | 13.8 [13.0-36.2] | 96.4 [74.6-121.7] | 65.4 [60.5-105.1] | 63.1 [61.3-64.5] | 60.0 [57.4-63.5] |
| a private ring per producer | 14.1 [13.4-39.8] | 104.2 [81.5-145.8] | 64.3 [58.3-93.3] | 63.0 [61.5-70.5] | 65.9 [62.6-70.0] |

* Processes behave like threads: a shared ring drops from ~13M with one producer to 7-10M with 2 to 6, and per-CPU or private rings remove the drop.
* The one-producer cell is bimodal (12.6 or 34M in the same configuration) for all four layouts, the consumer-caught-up state seen before.
* **Per-CPU and private rings plateau at 60-65M from three producers up; one shared ring with 4 KB blocks reaches 78-102M.** *Corrected below ("Why", section 4):* this was the consumer visiting each ring for only 64 records; with 1024 per visit per-CPU rings reach 158M.

### Block claims: block size sweep (B)

A producer claims B cache lines (64 B each) with one CAS and writes its records into the block; when the next record does not fit, the rest of the block is filled with a pad record and a new block is claimed. Every block is 64-byte aligned (the cursor starts at a page boundary and moves in multiples of 64). Commit, fence and the doorbell check stay per record, so only the claim granularity changes. One shared ring, median [min-max]:

| block | records per claim | pad | k=2 | k=4 | k=6 |
|---|---|---|---|---|---|
| per-record claim | 1 | 0% | 7.5 [7.3-10.4] | 9.4 [7.5-10.0] | 8.6 [8.4-9.9] |
| 1 line (64 B) | 1 | 37.5% | 8.5 [7.6-8.9] | 10.1 [9.5-12.0] | 10.9 [10.2-11.2] |
| 2 lines (128 B) | 3 | 0% | 23.6 [18.9-24.3] | 21.8 [20.3-35.1] | 24.9 [22.3-28.2] |
| 4 lines (256 B) | 6 | 6.3% | 19.1 [18.5-19.4] | 25.6 [24.5-35.2] | 34.4 [30.2-36.4] |
| 8 lines (512 B) | 12 | 6.3% | 23.4 [16.2-49.8] | 42.7 [37.1-49.3] | 65.4 [48.6-68.3] |
| 16 lines (1 KB) | 25 | 2.3% | 52.7 [26.3-72.9] | 63.4 [61.3-70.2] | 83.9 [80.5-92.9] |
| **32 lines (2 KB)** | 51 | 0% | 66.8 [20.5-85.2] | **100.0** [68.5-107.2] | 104.5 [98.6-116.0] |
| 64 lines (4 KB) | 102 | 0.4% | 50.9 [38.3-77.2] | 86.9 [78.6-99.3] | 93.1 [82.3-104.4] |
| 128 lines (8 KB) | 204 | 0.4% | 90.7 [22.6-136.8] | 102.7 [66.8-119.9] | 103.7 [83.3-120.0] |
| 256 lines (16 KB) | 409 | 0.1% | 94.6 [45.1-126.9] | 73.4 [69.6-92.2] | 100.2 [71.4-124.8] |

* Below about 2 KB, throughput rises with the number of records per claim (3 records: 22-25M, 12: 23-65M, 25: 53-84M). From 32 lines (about 50 records) it reaches ~100M and then stays flat, because the consumer, not the claim, is the limit (it processes at most 64 records per pass). The knee at 2 KB agrees with the distance result (writers 24-32 lines apart are fast) and with the 20-line streamer window in Intel's manual.
* One line per block holds a single 40-byte record and wastes 37.5% of the ring for no gain.
* Padding waste is under 3% from 1 KB up. Sizes that are not a multiple of 40 bytes waste the remainder of each block (6.3% at 256 B and 512 B).
* The runs vary a lot (for example 8 KB at k=2: 22.6-136.8M). Always read the min-max.

### Latency cost of blocks (C): paced 4 producers x 37.5k records/s, latency from send to receipt

| block | no idle flush | pad block if next record is >20 us away |
|---|---|---|
| per-record claim | p50 0.5, p99 8.3, max 143 us | |
| 512 B | p50 117, p99 317, max 579 us | p50 0.4, p99 15.5, max 159 us |
| 4 KB | p50 924, p99 2691, max 2833 us | p50 0.5, p99 14.0, max 186 us |
| 16 KB | p50 3672, p99 10791, max 10998 us | p50 0.5, p99 15.7, max 316 us |

* A producer that has claimed a block and is slow to fill it holds back every record committed after it, so latency grows with block size (head-of-line blocking): the consumer stops at the first uncommitted slot. The cost is the time to fill the block at the producer's rate.
* The fix is to give the block up when the producer goes idle. With a 20 us threshold the latency equals per-record claiming. At this rate (26.7 us between records per producer) it triggers on every record, so blocks degenerate to one record each and the ring is 92% padding; that is harmless because at 150k records/s in total there is no contention to avoid, but it wastes ring space, so a real implementation would size the idle threshold to the contention it is trying to avoid, or pad lazily.

### Distance test with processes (`claim -F`)

| writers' offset D (lines) | 0 | 8 | 16 | 24 | 32 | 64 |
|---|---|---|---|---|---|---|
| M units/s, median [min-max] of 5 | 13.2 [10.9-20.4] | 22.7 [17.0-26.3] | 35.7 [27.6-50.3] | 45.0 [29.2-55.5] | 50.4 [31.2-58.0] | 43.8 [28.3-53.8] |

A shared cursor with each process writing sequentially into its own slice: 47.0 [35.0-49.7]; a private cursor with the same claimed-position writes: 93.0 [92.1-96.1]. The ramp is the same as with threads: the effect is not an artefact of sharing an address space.

## Why: what the CPU documentation, the counters and the tests explain

The machine is an EPYC Rome guest: CPUID family 17h model 49 (0x31), i.e. Zen 2. Each claim below is tagged **documented** (a vendor document says it), **measured** (our data) or **inferred** (our reasoning, not directly tested). Documents read: AMD *Software Optimization Guide for Family 17h Models 30h and Greater* (56305 rev 3.00), AMD's 2022 GDC Ryzen optimization slides, Agner Fog's microarchitecture manual and instruction tables, Intel's optimization manuals. I could not download AMD's Processor Programming Reference (the network blocks amd.com), so the exact PMC definitions I used for `change_to_x` are the event names from `perf list`, not AMD's text.

### 1. Where the hand-off time comes from

* **documented** The L3 is a victim cache shared by the four cores of a CCX; it keeps shadow tags for each L2, and a miss that hits another core's L2 in the same CCX is served as a cache-to-cache transfer (guide 2.6.4). A line needed from another CCX has to go through the I/O die, which AMD's guides do not give a latency for. Published Zen 2 measurements (AnandTech, Threadripper PRO review; not EPYC Rome and not a guest) are 17-18 ns inside a CCX and about 80-113 ns across CCXs.
* **measured** `c2c_lat` one-way hand-off: about 45-60 ns on fast pairs and 210-250 ns on slow ones, and which pairs are slow changes between runs. Slower than the published figures, as expected for a VM, and it fits "the host moves vCPUs between CCXs (or sockets)". **inferred**: I cannot read the host topology, and the matrices are not clean cliques of four, so this remains a likely explanation for the bimodal run-to-run results, not a demonstrated one.
* **documented** (Agner, Zen 2) An in-cache `LOCK CMPXCHG`/`LOCK XADD` costs about 17 cycles, `XCHG r,m` 18, `MFENCE` 78. So a claim whose line is already in the core's own cache costs about 6 ns; a claim whose line is elsewhere costs a whole hand-off, 50-250 ns. That is a 10-40x swing, which is the size of our results.

### 2. A model that fits the claim results: hand-off time divided by burst length

When one thread repeats the CAS before the other core's request for the cursor line is serviced, it keeps the line and each claim costs about 6 ns. When the threads alternate strictly, every claim pays a hand-off. Cost per claim is roughly (hand-off time) / (claims per burst).
* **measured** `l2_request_g1.change_to_x` counts stores to a line the core holds shared. A CAS that follows a load of the same line produces one per hand-off, so per claim it is about 1 / burst length. Per claim: 0.22-0.55 with writers adjacent (burst about 2-5, matching the reviewer's count of 1.9), 0.01 with writers 32 lines apart (burst of 100 or more), 0.01-0.04 with no cursor at all.
* **measured** With one cursor and many claimers the hand-offs are serialised through that one line, so total claims per second is bounded by 1 / hand-off time: 100-250 ns gives 4-10M claims/s, which is the 7-10M records/s of the per-record shared ring (`blocks_A.log`). Batching raises records per claim, not claims per second. To reach the consumer's ~100M records/s the claim has to cover at least 10-25 records, and the observed block-size knee is at 25-50 records (1-2 KB). That is consistent with a hand-off of roughly 250 ns (`blocks_B.log`).
* This explains, with one mechanism: why fetch-add equals CAS, why `PAUSE`/back-off did not help, why a fence is only +10%, why claim batching and block claims scale, why per-producer rings scale (no shared cursor, so no hand-offs), and why per-CPU rings scale (the cursor line stays in the CPU's own cache except when a thread migrates).

### 3. What sets the burst length, and the part that is still open

The burst is long when the claim loop body is short. Payload stores that have to wait for a line (a cold line, or one another core holds) lengthen the body, because x86 locked instructions are ordered after earlier stores in program order (**documented** in Intel's SDM and AMD's APM; I did not re-read either this session, so I rely on Agner's note that locked instructions drain at ~17 cycles when nothing is pending and on the general rule). The Zen 2 store queue has 48 entries and the load-store unit tracks 22 outstanding misses (guide 2.12), so plain stores to missing lines overlap well, and only a locked instruction forces them to finish first.
* **measured** With a shared cursor, throughput depends on how close the other producer's concurrent stores are (distance test: 13M adjacent, 50M at 32 lines, flat beyond; thread and process versions agree).
* **measured, new** Without a cursor, adjacency does **not** hurt. `claim -m pre` plans slot ownership in advance (no atomics, two processes, 64-byte records written to the same 256 MiB buffer): strictly alternating lines 108M units/s, random runs of mean 2: 95M, mean 4: 94M, regular runs of 2 and 4: 69M and 117M, all with `change_to_x` of 0.01-0.04. The same interleaving of addresses is 10-14M when the slots come from a contended CAS cursor. So interleaved stores to neighbouring lines are harmless in themselves, and irregular strides are harmless in themselves, which rules out "irregular access defeats the prefetcher" (my earlier guess) and also "writes next to another core's lines are slow" as complete explanations. What hurts is neighbouring stores plus the locked cursor.
* **documented, candidate only** AMD describes an L2 Stream prefetcher (ascending/descending sequential lines) and an L2 Up/Down prefetcher ("fetch the next or previous line for all memory accesses"), plus L1 stream, stride and region prefetchers. Intel documents the L2 streamer running up to 20 lines ahead, triggered by loads, stores and RFOs, within a 4 KB page, and a spatial prefetcher pairing 128-byte halves. If a core's prefetch brings in the neighbour core's next slot, that store needs an ownership transfer before its next locked claim can complete, which would shorten bursts, and the distance at which the effect disappears (about 20-32 lines) fits the 20-line window. But the planned-interleave test shows the same neighbouring-line pattern is harmless without the CAS, and the counters did not show extra prefetch fills at D=0 vs D=32 (hardware-prefetch fill counts were within 12%, and `perf stat` flattened the throughput difference in that run), so this is **unconfirmed**. A direct test needs the prefetchers switched off; the guest does not allow it. A host with writable prefetch MSRs, or an Intel host (where the 20-line window is documented), would settle it.

### 4. The per-CPU ring plateau (60-65M) was my consumer loop, not the hardware (corrected after the consumer microbenchmark)

The previous version of this section said the consumer reads several rings about 30% slower and left the cause open. The consumer-only benchmark below shows the cause, and that the earlier "drain" figures (110M for one ring, 76-85M for four) were also inflated by page faults.

**`consumer_bench`** fills the rings first (no producer running), then times only the drain with ring.h's own `ring_next`/`ring_release`; 1.5M records of 40 bytes; ns per record, median of 3 invocations (each the min of 5 drains); `results_ringprobe/consumer.log`, `debug/run_consumer.sh`, `debug/consumer_summary.py`:

| what varies | ns per record |
|---|---|
| 1 ring, 64 records per visit | 3.7 |
| 4 rings drained one after another (seq), 64 per visit | 3.7 |
| 8 rings drained one after another (seq) | 3.7 |
| 2 rings, round-robin, 64 per visit | 4.1 |
| 4 rings, round-robin, 64 per visit | 5.0-5.3 (self-filled 5.3, filled by another CPU 4.5, cold 5.0) |
| 8 rings, round-robin, 64 per visit | 5.7-6.0 |
| 4 or 8 rings, round-robin, 1024 per visit | 4.3-4.4 (1 ring at 1024: 4.0-4.3) |
| 4 rings, round-robin, 64 per visit, software prefetch 8 / 32 / 128 records ahead | 4.3 / 4.3 / 4.0 (without: 4.9) |
| 4 rings (4 MB of data that fits an L3) vs 1 ring | 4.7-5.4 vs 3.6 |
| 1 ring, data written by another process, consumer's first touch faults | 7.0 (3.7 with the mapping pre-populated) |
| 4 rings, same | 7.6 (5.0 pre-populated) |

* **measured** The cost of several rings is switching rings, not the number of rings or their layout: draining one ring completely and then the next is as fast as one ring (3.7 ns). Round-robin with 64 records per visit costs about 100 ns per visit at 4 rings and 150 ns at 8 (extra ns per record x 64), the price of a few cache misses at the start of each visit. A visit of 1024 records amortises it; software prefetch of the stream hides it.
* **inferred** The first lines of each visit are not yet in the L1/L2: the hardware stream prefetchers have to re-find a stream that the consumer left n visits ago. AMD lists an L2 stream prefetcher and L1 stream, stride and region prefetchers (GDC slides) but gives no table size, so I cannot say which structure is the limit.
* **measured** First-touch page faults in the consumer's own mapping cost about 3 ns per record (47% of the single-ring drain), because a process whose peers wrote the shared file has an empty page table for it. `MADV_POPULATE_WRITE` before the drain removes them. This also contaminated the `-D` drain figures above (110M vs 80M), which is why those were far below the 250M of the clean benchmark.
* **measured, live** With 4-6 producer processes (`results_ringprobe/live_consumer.log`, `debug/run_live_consumer.sh`), M records/s, median of 5 [min-max]: 8 per-CPU rings with 64 records per visit **72 [65-86] / 82 [61-93]** (k=4 / k=6), the same with the consumer's mapping populated 69 / 77, populated and **1024 records per visit 158 [153-162] / 159 [158-161]**, plus prefetching the next ring's head 157 / 161. One shared ring with 4 KB blocks: 99 / 102 at 64 per visit, 118 / 121 at 1024 (populated). So the per-CPU plateau at 60-65M came from the 64-record visit that `server.c` uses (`MAXV`) applied to several rings, and with a 1024-record visit per-CPU rings are the fastest layout measured here (about 2x one blocked ring). Populating alone changes little in the live runs because the rings wrap and fault only once per page.
* **consequence for the block-size sweep** The table in "Block claims" used 64-record visits, so its ~100M plateau was partly the consumer. Repeating it with a populated consumer at 1024 per visit (`blocks_B_v1024.log`, one shared ring, median of 5 [min-max], k=4 / k=6): per-record claim 9.6 / 9.8; 256 B blocks 27 / 37; 512 B 45 / 66; 1 KB 54 / 87; 2 KB 77 [58-109] / 110; **4 KB 116 [98-119] / 128 [99-143]**; 8 KB 111 [79-140] / 103 [63-160]. The knee moves from about 2 KB to about 4 KB (roughly 100 records per claim), and the plateau is 110-130M.

### What this changes in the earlier conclusions
* The ordering of causes is now: (1) a contended cursor line, with throughput set by hand-off time over burst length; (2) payload writes close together shortening bursts, mechanism unconfirmed; (3) consumer loop overheads that are fixable in software: pre-populate the mapping, and do not switch rings every 64 records.
* Per-CPU rings are the best layout measured once the consumer visits each ring in batches of about 1000 records: 158M records/s with 4-6 producers. `server.c`'s `MAXV` of 64 is a bound on the record array, not something the ring needs; with per-CPU rings the consumer has to be able to take much larger batches (or process a ring in place without copying out pointers).
* Costs of per-CPU rings that remain: reordering after a producer migrates (6.8% at a forced migration every 1000 records), empty-ring sweep cost, the 128-futex limit of `futex_waitv`, and no way to identify a dead producer.
