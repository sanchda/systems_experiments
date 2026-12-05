// ringpercpu: per-CPU rings over the unmodified ring.h, to test the "one ring per core" design (see ringprobe_findings.md).
//
// Producers (threads, each with its own ring_t handle per ring, like client -c k) push every record with the real ring_push() to the ring
// of the CPU they are running on right now: ring index = sched_getcpu() % nrings.  One consumer sweeps all rings (at most 64 records per
// ring per pass, like server.c) and releases each.  -n 1 puts every producer on one shared ring, which is the baseline in the same code.
//
//   -k producers   -n rings   -c total records   -s ring MiB   -l payload bytes (>= 16)   -C producer CPUs (comma list; none = unpinned)
//   -M n    migrate: every n records a producer moves itself to a random CPU of the -C list (forces the preemption/migration case)
//   -S cpu  consumer CPU      -W z|r  consumer spins / sleeps (r: futex_waitv over every ring's doorbell, 10 ms cap)
// Each record carries (producer id, sequence).  The consumer counts records that arrive after a later one from the same producer
// ("reordered"): with per-CPU rings a producer that migrates between two pushes can be read out of order.
#include "ring.h"
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <getopt.h>

#ifndef SYS_futex_waitv
#define SYS_futex_waitv 449
#endif
#ifndef FUTEX_32
#define FUTEX_32 2
#endif
struct fwv { uint64_t val, uaddr; uint32_t flags, reserved; };

#define MAXR 512
static int nprod = 1, nrings = 1, plen = 24, migrate_every, ccpu = 3, pcpu[64], npcpu;
static uint64_t total = 20000000, rmib = 8;
static char wmode = 'z';
static const char *path = "/dev/shm/ringpercpu";
static _Atomic int go;
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static void pin(int cpu) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); sched_setaffinity(0, sizeof s, &s); }

typedef struct { int id; uint64_t n, ring_changes; } parg_t;

static void *producer(void *a) {
  parg_t *pa = a;
  if (npcpu && !migrate_every) pin(pcpu[pa->id % npcpu]);
  static __thread ring_t rs[MAXR];
  for (int i = 0; i < nrings; i++) {
    char p[4200]; snprintf(p, sizeof p, "%s.%d", path, i);
    if (ring_open(&rs[i], p, 5000)) { perror("ring_open"); exit(1); }
  }
  uint8_t rec[512]; memset(rec, 'x', sizeof rec);
  unsigned seed = 12345 + pa->id; int last = -1;
  while (!atomic_load(&go)) ring_cpu_relax();
  for (uint64_t seq = 0; seq < pa->n; seq++) {
    if (migrate_every && seq % migrate_every == 0 && npcpu) pin(pcpu[rand_r(&seed) % npcpu]);
    int ri = sched_getcpu() % nrings;
    if (last >= 0 && ri != last) pa->ring_changes++;
    last = ri;
    memcpy(rec, &(uint32_t){pa->id}, 4); memcpy(rec + 4, &seq, 8);
    int rc;
    while ((rc = ring_push(&rs[ri], rec, plen)) == -1) ring_cpu_relax(); // full: wait for the consumer
    if (rc) { fprintf(stderr, "ring_push rc=%d\n", rc); exit(1); }
  }
  return NULL;
}

int main(int argc, char **argv) {
  int o;
  while ((o = getopt(argc, argv, "k:n:c:s:l:C:M:S:W:p:")) != -1) switch (o) {
    case 'k': nprod = atoi(optarg); break; case 'n': nrings = atoi(optarg); break; case 'c': total = strtoull(optarg, 0, 10); break;
    case 's': rmib = strtoull(optarg, 0, 10); break; case 'l': plen = atoi(optarg); break; case 'M': migrate_every = atoi(optarg); break;
    case 'S': ccpu = atoi(optarg); break; case 'W': wmode = optarg[0]; break; case 'p': path = optarg; break;
    case 'C': for (char *t = strtok(optarg, ","); t; t = strtok(0, ",")) pcpu[npcpu++] = atoi(t); break;
    default: return 2;
  }
  if (plen < 16 || nrings > MAXR || nprod > 64) return 2;
  pin(ccpu);
  static ring_t rs[MAXR];
  for (int i = 0; i < nrings; i++) {
    char p[4200]; snprintf(p, sizeof p, "%s.%d", path, i); unlink(p);
    if (ring_create(&rs[i], p, rmib << 20)) { perror("ring_create"); return 1; }
  }
  pthread_t th[64]; static parg_t pa[64];
  for (int i = 0; i < nprod; i++) { pa[i] = (parg_t){.id = i, .n = total / nprod + (i < (int)(total % nprod))}; pthread_create(&th[i], 0, producer, &pa[i]); }
  usleep(300000);
  static uint64_t lastseq[64]; static int seen[64];
  uint64_t got = 0, reordered = 0, batches = 0, sleeps = 0, t0 = now_ns(); atomic_store(&go, 1);
  uint32_t len;
  while (got < total) {
    uint64_t n = 0;
    for (int i = 0; i < nrings; i++) {
      ring_t *q = &rs[i]; uint64_t m = 0; const uint8_t *p;
      while (m < 64 && (p = ring_next(q, &len))) {
        uint32_t id; uint64_t seq; memcpy(&id, p, 4); memcpy(&seq, p + 4, 8);
        if (seen[id] && seq < lastseq[id]) reordered++; else { lastseq[id] = seq; seen[id] = 1; }
        m++;
      }
      if (m) { got += m; batches++; ring_release(q); n += m; }
    }
    if (n || wmode == 'z') { if (!n) ring_cpu_relax(); continue; }
    // Sleep: announce on every ring, re-check, then wait on all doorbells at once (futex_waitv, Linux 5.16+).
    struct fwv w[MAXR]; int found = 0;
    for (int i = 0; i < nrings; i++) atomic_store(&rs[i].c->sleeping, 1);
    atomic_thread_fence(memory_order_seq_cst);
    for (int i = 0; i < nrings; i++) {
      w[i] = (struct fwv){.val = atomic_load(&rs[i].c->doorbell), .uaddr = (uint64_t)(uintptr_t)&rs[i].c->doorbell, .flags = FUTEX_32};
      uint64_t h; if (ring_committed(&rs[i], &h)) found = 1;
    }
    if (!found) {
      struct timespec to; clock_gettime(CLOCK_MONOTONIC, &to); to.tv_nsec += 10000000; if (to.tv_nsec >= 1000000000) { to.tv_sec++; to.tv_nsec -= 1000000000; }
      sleeps++; syscall(SYS_futex_waitv, w, nrings, 0, &to, CLOCK_MONOTONIC);
    }
    for (int i = 0; i < nrings; i++) atomic_store_explicit(&rs[i].c->sleeping, 0, memory_order_relaxed);
  }
  uint64_t t1 = now_ns(), changes = 0, doorbells = 0, active = 0;
  for (int i = 0; i < nrings; i++) { ring_release(&rs[i]); doorbells += rs[i].c->wakes_sent; active += rs[i].rtail != 0; }
  for (int i = 0; i < nprod; i++) { pthread_join(th[i], 0); changes += pa[i].ring_changes; }
  double s = (t1 - t0) / 1e9;
  printf("k=%d rings=%d M=%d W=%c  %.2f Mrec/s  rec/batch=%.1f  reordered=%lu (%.4f%%)  ring_changes=%lu  active_rings=%lu sleeps=%lu doorbells=%lu\n", nprod, nrings, migrate_every, wmode,
         got / s / 1e6, (double)got / batches, (unsigned long)reordered, 100.0 * reordered / got, (unsigned long)changes, (unsigned long)active, (unsigned long)sleeps, (unsigned long)doorbells);
  for (int i = 0; i < nrings; i++) { char p[4200]; snprintf(p, sizeof p, "%s.%d", path, i); unlink(p); }
  return 0;
}
