// claim: the shared-cursor cost with no ring around it (todo.md item 1, generalised).
// k threads each loop { claim G units from one shared 64-bit cursor; do `work` units of private work per unit }.
//   -S     like -d but each thread writes sequentially into its own slice of the big buffer (shared cursor, private payload stream)
//   -D n   with -d: thread i's address is shifted by i*n cache lines (the reviewer's proximity test: same claim order, writers n lines apart)
//   -b KiB shared-buffer size (power of two) for -d
//   -m cas|faa|racy|none   claim primitive; `none` = a private cursor per thread (the control: same code, nothing shared)
//   -k threads  -G units per claim  -w ns of private work per unit (busy loop on the TSC)  -n total units  -C cpu list
// -d: the unit's bytes go to the claimed offset in a shared buffer (what a ring does) instead of a private one; -r record bytes.
// Private work is writing 40 bytes into a thread-private buffer when -w 0, else a calibrated pause loop.
// Prints units/s, claims/s, and ns per claim per the serialised claim stream (1e9 / claims/s).
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <getopt.h>
#include <x86intrin.h>

static alignas(128) _Atomic uint64_t cursor;
static alignas(128) _Atomic int go;
static int K = 1, G = 1, wns = 0, cpus[64], ncpu; static uint64_t N = 40000000; static char mode[8] = "cas";
static double tsc_per_ns; static uint8_t *shared_buf; static int shared_data, slice, dist; /* -D lines: thread i writes its claimed slot shifted by i*D lines */ static int rec = 40; // -d: write at the claimed position of a shared buffer
static uint32_t SHBUF = 256u << 20;
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
typedef struct { alignas(128) int id; uint64_t units, claims; } targ_t;

static void *thr(void *a) {
  targ_t *t = a;
  if (ncpu) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpus[t->id % ncpu], &s); sched_setaffinity(0, sizeof s, &s); }
  uint8_t *buf = aligned_alloc(4096, 1 << 20); memset(buf, 0, 1 << 20);
  alignas(128) _Atomic uint64_t mine = 0; // the `none` control
  uint64_t share = N / K, done = 0, off = 0, claims = 0, wt = (uint64_t)(wns * tsc_per_ns);
  while (!atomic_load(&go)) _mm_pause();
  int mcas = !strcmp(mode, "cas"), mfaa = !strcmp(mode, "faa"), mracy = !strcmp(mode, "racy");
  while (done < share) {
    uint64_t pos;
    if (mfaa) pos = atomic_fetch_add_explicit(&cursor, G, memory_order_relaxed);
    else if (mcas) { pos = atomic_load_explicit(&cursor, memory_order_relaxed); while (!atomic_compare_exchange_weak_explicit(&cursor, &pos, pos + G, memory_order_relaxed, memory_order_relaxed)); }
    else if (mracy) { pos = atomic_load_explicit(&cursor, memory_order_relaxed); atomic_store_explicit(&cursor, pos + G, memory_order_relaxed); } // NOT a correct claim: plain load+store, no locked op
    else { pos = atomic_load_explicit(&mine, memory_order_relaxed); atomic_store_explicit(&mine, pos + G, memory_order_relaxed); pos += (uint64_t)t->id * (SHBUF / rec / K); } // disjoint slices of the big buffer
    (void)pos; claims++;
    for (int i = 0; i < G; i++) {
      if (wt) { uint64_t e = __rdtsc() + wt; while (__rdtsc() < e) _mm_pause(); }
      else if (slice) { memset(shared_buf + (((uint64_t)t->id * (SHBUF / K) + off) & (SHBUF - 1)), 1, rec); off = (off + rec) & (SHBUF / K - 1) & ~63u; }
      else if (shared_data) { memset(shared_buf + (((pos + i) * rec + (uint64_t)t->id * dist * 64) & (SHBUF - 1)), 1, rec); }
      else { memset(buf + off, 1, rec); off = (off + rec) & ((1 << 20) - 64); }
    }
    done += G;
  }
  t->units = done; t->claims = claims; return NULL;
}

int main(int argc, char **argv) {
  int o;
  while ((o = getopt(argc, argv, "m:k:G:w:n:C:dSr:b:D:")) != -1) switch (o) {
    case 'm': snprintf(mode, sizeof mode, "%s", optarg); break; case 'k': K = atoi(optarg); break; case 'G': G = atoi(optarg); break;
    case 'b': SHBUF = (uint32_t)atoi(optarg) << 10; break; case 'D': dist = atoi(optarg); break; case 'S': slice = 1; shared_data = 1; break; case 'd': shared_data = 1; break; case 'r': rec = atoi(optarg); break; case 'w': wns = atoi(optarg); break; case 'n': N = strtoull(optarg, 0, 10); break;
    case 'C': for (char *p = strtok(optarg, ","); p; p = strtok(0, ",")) cpus[ncpu++] = atoi(p); break; default: return 2; }
  uint64_t a = now_ns(), c0 = __rdtsc(); while (now_ns() - a < 50000000); tsc_per_ns = (double)(__rdtsc() - c0) / (now_ns() - a);
  shared_buf = aligned_alloc(4096, SHBUF + 4096); memset(shared_buf, 0, SHBUF + 4096); // slack: a record may start at the last byte offset
  pthread_t th[64]; static targ_t ta[64];
  for (int i = 0; i < K; i++) { ta[i].id = i; pthread_create(&th[i], 0, thr, &ta[i]); }
  usleep(100000); uint64_t t0 = now_ns(); atomic_store(&go, 1);
  uint64_t u = 0, c = 0; for (int i = 0; i < K; i++) { pthread_join(th[i], 0); u += ta[i].units; c += ta[i].claims; }
  double s = (now_ns() - t0) / 1e9;
  printf("m=%s d=%d r=%d k=%d G=%d w=%d  %.1f Munits/s  %.2f Mclaims/s  %.0f ns/claim(serial)\n", mode, shared_data, rec, K, G, wns, u / s / 1e6, c / s / 1e6, s * 1e9 / c);
  return 0;
}
