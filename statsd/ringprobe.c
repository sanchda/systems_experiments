// ringprobe: isolates why multi-producer ring throughput falls (todo.md item 1).  Uses ring.h's layout and ring_open/create/next/release
// unchanged, but has its own push so the cost centres can be toggled at run time:
//   -G n   claim n records per CAS (one reserve, n headers+payloads written)
//   -F     drop the per-record seq_cst fence (only valid with a spinning consumer, which never announces sleep)
//   -X     replace CAS by fetch_add (full-ring check done before, may overshoot slightly; ring sized so it never fills)
//   -N     no PAUSE in any spin loop (Agner: PAUSE is ~65 cycles on Zen 2)
//   -R     private rings: producer i gets its own ring file (path.i) and the consumer sweeps all rings.  No line is shared between
//          producers at all; tests whether sharing `reserve` is what costs (todo.md item 1)
//   -B n   consumer batch cap before ring_release (default 64 = server.c MAXV)
//   -P     pre-fault the data pages (consumer's and every producer's own mapping) before the timed run (MADV_POPULATE_WRITE)
//   -W r|z consumer waits on futex / spins
//   -k n   producers (threads, each with its own ring_open, like client -c k), -c N total records, -s ring bytes, -l payload len
//   -C list  CPUs for producers (comma), -S cpu for consumer
// Prints one line: metrics/s, mean records per ring_next batch, counters.
#include "ring.h"
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <getopt.h>

#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif

static int G = 1, nofence, use_fa, populate, nprod = 1, plen = 24;
static uint64_t total = 20000000, rsize = 256ull << 20;
static int maxbatch = 64, priv, nopause;
#define RELAX() do { if (!nopause) ring_cpu_relax(); } while (0)
static char wmode = 'z';
static int pcpu[64], npcpu, ccpu = 3;
static const char *path = "/dev/shm/ringprobe.ring";
static _Atomic int go;
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static void pin(int cpu) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); sched_setaffinity(0, sizeof s, &s); }

typedef struct { int id; uint64_t n; } parg_t;

static void *producer(void *a) {
  parg_t *pa = a;
  if (npcpu) pin(pcpu[pa->id % npcpu]);
  char pp[4200]; snprintf(pp, sizeof pp, "%s.%d", path, pa->id);
  ring_t r; if (ring_open(&r, priv ? pp : path, 5000)) { perror("ring_open"); exit(1); }
  ring_ctl_t *c = r.c;
  if (populate) madvise(r.data, 2 * r.size, MADV_POPULATE_WRITE); // this thread's own page tables: each ring_open mapping faults separately
  char payload[512]; memset(payload, 'x', sizeof payload);
  uint64_t need = ring_need(plen), n = pa->n, sent = 0;
  while (!atomic_load(&go)) ring_cpu_relax();
  while (sent < n) {
    uint64_t g = (n - sent) < (uint64_t)G ? (n - sent) : (uint64_t)G, want = g * need;
    uint64_t pos = atomic_load_explicit(&c->reserve, memory_order_relaxed);
    if (use_fa) {
      for (;;) {
        if (pos + want - r.tail_cache > r.size) {
          r.tail_cache = atomic_load_explicit(&c->tail, memory_order_acquire);
          if (pos + want - r.tail_cache > r.size) { RELAX(); pos = atomic_load_explicit(&c->reserve, memory_order_relaxed); continue; }
        }
        break;
      }
      pos = atomic_fetch_add_explicit(&c->reserve, want, memory_order_relaxed); // may overshoot the free space: only used with a big ring
    } else {
      for (;;) {
        if (pos + want - r.tail_cache > r.size) {
          r.tail_cache = atomic_load_explicit(&c->tail, memory_order_acquire);
          if (pos + want - r.tail_cache > r.size) { RELAX(); pos = atomic_load_explicit(&c->reserve, memory_order_relaxed); continue; }
        }
        if (atomic_compare_exchange_weak_explicit(&c->reserve, &pos, pos + want, memory_order_relaxed, memory_order_relaxed)) break;
      }
    }
    for (uint64_t i = 0; i < g; i++) {
      uint8_t *w = r.data + ((pos + i * need) & (r.size - 1));
      memcpy(w + 8, payload, plen);
      atomic_store_explicit((_Atomic uint64_t *)w, (uint64_t)plen + 1, memory_order_release);
    }
    if (!nofence) atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&c->sleeping, memory_order_relaxed) && atomic_exchange_explicit(&c->sleeping, 0, memory_order_relaxed)) {
      atomic_fetch_add(&c->doorbell, 1); atomic_fetch_add_explicit(&c->wakes_sent, 1, memory_order_relaxed);
      ring_futex(&c->doorbell, FUTEX_WAKE, 1, NULL);
    }
    sent += g;
  }
  ring_close(&r);
  return NULL;
}

int main(int argc, char **argv) {
  int o;
  while ((o = getopt(argc, argv, "B:G:FXPRNW:k:c:s:l:C:S:p:")) != -1) switch (o) {
    case 'N': nopause = 1; break; case 'R': priv = 1; break; case 'B': maxbatch = atoi(optarg); break; case 'G': G = atoi(optarg); break; case 'F': nofence = 1; break; case 'X': use_fa = 1; break; 
    case 'P': populate = 1; break; case 'W': wmode = optarg[0]; break; case 'k': nprod = atoi(optarg); break;
    case 'c': total = strtoull(optarg, 0, 10); break; case 's': rsize = strtoull(optarg, 0, 10) << 20; break; case 'l': plen = atoi(optarg); break;
    case 'S': ccpu = atoi(optarg); break; case 'p': path = optarg; break;
    case 'C': for (char *t = strtok(optarg, ","); t; t = strtok(0, ",")) pcpu[npcpu++] = atoi(t); break;
    default: return 2;
  }
  pin(ccpu);
  static ring_t rs[64]; int nr = priv ? nprod : 1; char pp[64][4200];
  for (int i = 0; i < nr; i++) { snprintf(pp[i], sizeof pp[i], priv ? "%s.%d" : "%s", path, i); unlink(pp[i]); }
  uint64_t t_setup = now_ns();
  for (int i = 0; i < nr; i++) {
    if (ring_create(&rs[i], pp[i], rsize)) { perror("ring_create"); return 1; }
    if (populate) madvise(rs[i].data, 2 * rsize, MADV_POPULATE_WRITE);
  }
  ring_t r = rs[0];
  t_setup = now_ns() - t_setup;
  pthread_t th[64]; parg_t pa[64];
  for (int i = 0; i < nprod; i++) { pa[i] = (parg_t){i, total / nprod + (i < (int)(total % nprod)) }; pthread_create(&th[i], 0, producer, &pa[i]); }
  usleep(200000); // let producers open (their mmaps/faults are setup, not timed)
  uint64_t idle = 0, t_prog = now_ns(), got = 0, batches = 0, nmax = 0, maxb = 0;
  uint64_t t0 = now_ns(); atomic_store(&go, 1);
  uint32_t len;
  while (got < total) {
    uint64_t n = 0;
    for (int i = 0; i < nr; i++) { // with -R sweep every private ring; otherwise nr == 1
      ring_t *q = &rs[i]; uint64_t m = 0;
      while (m < (uint64_t)maxbatch && ring_next(q, &len)) m++; // like server.c's MAXV: unbounded reads would run past `reserve` into uncleared lap-old data
      if (m) { got += m; batches++; if (m > maxb) maxb = m; if (m < 4) nmax++; ring_release(q); n += m; }
    }
    if (n) t_prog = now_ns();
    else if (wmode == 'z') { RELAX();
      if (!(++idle & 0xfffff) && now_ns() - t_prog > 3000000000ull) { // watchdog: the consumer has seen no record for 3 s
        uint64_t h = *(uint64_t *)(r.data + (r.rtail & (r.size - 1)));
        fprintf(stderr, "STALL got=%lu reserve=%lu tail=%lu rtail=%lu hdr@rtail=%lu size=%lu\n", (unsigned long)got, (unsigned long)r.c->reserve,
                (unsigned long)r.c->tail, (unsigned long)r.rtail, (unsigned long)h, (unsigned long)r.size);
        return 3; } }
    else ring_wait(&r, RING_WAIT_FUTEX, 0, NULL);
  }
  uint64_t t1 = now_ns();
  for (int i = 0; i < nr; i++) ring_release(&rs[i]);
  for (int i = 0; i < nprod; i++) pthread_join(th[i], 0);
  double s = (t1 - t0) / 1e9;
  printf("k=%d G=%d F=%d X=%d P=%d R=%d W=%c  %.2f Mrec/s  rec/batch=%.1f  tiny_batches=%.0f%%  sleeps=%lu doorbells=%lu setup_ms=%.1f\n", nprod, G, nofence, use_fa, populate, priv, wmode,
         got / s / 1e6, (double)got / batches, 100.0 * nmax / batches, (unsigned long)r.c->sleeps, (unsigned long)r.c->wakes_sent, t_setup / 1e6);
  for (int i = 0; i < nr; i++) unlink(pp[i]);
  return 0;
}
