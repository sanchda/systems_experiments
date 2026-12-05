// consumer_bench: the consumer side of the ring on its own (no producers running while it is timed).
//
// Question: why does draining the same records from several rings take longer than from one ring (ringpercpu -D: ~110M vs ~80M records/s)?
// The rings are filled first, then only the drain is timed, using ring.h's own ring_next / ring_release.
//
//   -n rings      the same total number of records is split evenly across n rings (each its own file, double-mapped, as in ring.h)
//   -c records    total records (40 bytes each: 8-byte header, 24-byte payload)        -s MiB   ring size (must hold its share)
//   -o rr|seq     rr: sweep the rings round-robin, at most -b records from a ring per visit.  seq: empty ring 0 completely, then ring 1, ...
//   -b n          records per visit before ring_release (server.c uses 64)
//   -f self|other|cold    who wrote the data: this CPU, another CPU (-F), or this CPU followed by a 256 MiB read that pushes it out of the caches
//   -S cpu -F cpu  consumer CPU, filler CPU
//   -p n          software prefetch: issue __builtin_prefetch for the line n records ahead of the read cursor (0 = off)
//   -i            interleave the data: records are written alternately to ring 0,1,..n-1 (as producers on different CPUs do) instead of one ring after another
//   -x            fill in a forked child (its own address space), so the consumer's first touch of each page faults inside the timed drain, as with separate producer processes
//   -P            MADV_POPULATE_WRITE the consumer's mapping before the timed drain
//   -t n          repeat the drain n times in the same process (rings are refilled each time); the minimum and median are printed
// Prints ns per record for the drain only.
#include "ring.h"
#include <getopt.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/wait.h>

#define MAXR 64
static int fork_fill, populate, nrings = 1, seq_mode, batch = 64, prefetch, interleave, trials = 1, ccpu = 3, fcpu = 4;
static uint64_t total = 1500000, rmib = 64;
static char fill_mode = 's';
static const char *path = "/dev/shm/consumer_bench";

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static void pin(int cpu) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); sched_setaffinity(0, sizeof s, &s); }
static int cmp64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }

static ring_t rs[MAXR];

static void *filler(void *arg) {
  int cpu = *(int *)arg;
  if (cpu >= 0) pin(cpu);
  uint64_t per = total / nrings, pos[MAXR] = {0}, payload[3] = {1, 2, 3};
  uint64_t n = per * nrings;
  for (uint64_t i = 0; i < n; i++) {
    int r = interleave ? (int)(i % nrings) : (int)(i / per);
    uint8_t *w = rs[r].data + (pos[r] & (rs[r].size - 1));
    memcpy(w + 8, payload, 24);
    atomic_store_explicit((_Atomic uint64_t *)w, 25, memory_order_release); // len 24 + 1
    pos[r] += 40;
  }
  for (int r = 0; r < nrings; r++) atomic_store(&rs[r].c->reserve, pos[r]);
  return NULL;
}

static uint8_t *evict_buf;
static void evict(void) {
  volatile uint64_t sum = 0;
  for (size_t i = 0; i < (256u << 20); i += 64) sum += evict_buf[i];
  (void)sum;
}

static uint64_t drain(void) {
  uint64_t per = (total / nrings) * nrings, got = 0;
  uint64_t t0 = now_ns();
  uint32_t len;
  if (seq_mode) {
    for (int i = 0; i < nrings; i++) {
      ring_t *q = &rs[i];
      uint64_t want = total / nrings, have = 0;
      while (have < want) {
        uint64_t m = 0;
        while (m < (uint64_t)batch && have + m < want) {
          if (prefetch) __builtin_prefetch(q->data + ((q->rtail + (uint64_t)prefetch * 40) & (q->size - 1)), 0, 0);
          if (!ring_next(q, &len)) break;
          m++;
        }
        have += m; got += m; ring_release(q);
      }
    }
  } else {
    while (got < per) {
      for (int i = 0; i < nrings; i++) {
        ring_t *q = &rs[i]; uint64_t m = 0;
        while (m < (uint64_t)batch) {
          if (prefetch) __builtin_prefetch(q->data + ((q->rtail + (uint64_t)prefetch * 40) & (q->size - 1)), 0, 0);
          if (!ring_next(q, &len)) break;
          m++;
        }
        if (m) { got += m; ring_release(q); }
      }
    }
  }
  return now_ns() - t0;
}

int main(int argc, char **argv) {
  int o;
  while ((o = getopt(argc, argv, "n:c:s:o:b:f:S:F:p:it:Px")) != -1) switch (o) {
    case 'n': nrings = atoi(optarg); break; case 'c': total = strtoull(optarg, 0, 10); break; case 's': rmib = strtoull(optarg, 0, 10); break;
    case 'o': seq_mode = optarg[0] == 's'; break; case 'b': batch = atoi(optarg); break; case 'f': fill_mode = optarg[0]; break;
    case 'S': ccpu = atoi(optarg); break; case 'F': fcpu = atoi(optarg); break; case 'p': prefetch = atoi(optarg); break;
    case 'P': populate = 1; break; case 'x': fork_fill = 1; break; case 'i': interleave = 1; break; case 't': trials = atoi(optarg); break; default: return 2;
  }
  if (nrings > MAXR || (total / nrings) * 40 > (rmib << 20) - 4096) { fprintf(stderr, "ring too small for its share\n"); return 2; }
  pin(ccpu);
  evict_buf = malloc(256u << 20); memset(evict_buf, 1, 256u << 20);
  uint64_t res[64];
  for (int t = 0; t < trials; t++) {
    for (int i = 0; i < nrings; i++) {
      char p[4200]; snprintf(p, sizeof p, "%s.%d", path, i); unlink(p);
      if (ring_create(&rs[i], p, rmib << 20)) { perror("ring_create"); return 1; }
    }
    int cpu = fill_mode == 'o' ? fcpu : -1;
    if (fork_fill) { pid_t c = fork(); if (c == 0) { filler(&fcpu); _exit(0); } waitpid(c, 0, 0); } // separate address space: this process's page tables stay empty
    else if (fill_mode == 'o') { pthread_t th; pthread_create(&th, 0, filler, &cpu); pthread_join(th, 0); } else filler(&cpu);
    if (fill_mode == 'c') evict();
    if (populate) for (int i = 0; i < nrings; i++) madvise(rs[i].data, 2 * rs[i].size, 23); // MADV_POPULATE_WRITE: map every page now, outside the timed drain
    res[t] = drain();
    for (int i = 0; i < nrings; i++) { char p[4200]; snprintf(p, sizeof p, "%s.%d", path, i); unlink(p); ring_close(&rs[i]); }
  }
  uint64_t n = (total / nrings) * nrings;
  qsort(res, trials, sizeof *res, cmp64);
  printf("n=%d o=%s b=%d f=%c x=%d P=%d p=%d i=%d c=%lu  min %.2f ns/rec (%.1f M/s)  median %.2f ns/rec (%.1f M/s)\n", nrings, seq_mode ? "seq" : "rr", batch, fill_mode, fork_fill, populate, prefetch,
         interleave, (unsigned long)total, (double)res[0] / n, n * 1e3 / res[0], (double)res[trials / 2] / n, n * 1e3 / res[trials / 2]);
  return 0;
}
