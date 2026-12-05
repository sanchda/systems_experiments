// ringpercpu: ring layouts and claim strategies over ring.h, with SEPARATE PRODUCER PROCESSES, to measure the cost of receipt only.
//
// The consumer does no parsing: it walks records with ring_next, counts them, releases.  Producers write a 24-byte payload per record.
//
// Ring selection  (-a)   one: every producer uses ring 0 (-n 1)       cpu: ring = sched_getcpu() % nrings (per-CPU rings)
//                        id: ring = producer id % nrings (a private ring per producer when nrings >= producers)
// Claim strategy  (-B n) 0: the real ring_push(): one CAS per record
//                        n>0: BLOCK CLAIM.  A producer claims n cache lines (n*64 bytes) with one CAS, then writes records sequentially into its
//                        private block.  Blocks are multiples of 64 bytes taken from a cursor that starts at a page boundary, so every block is
//                        cache-line aligned.  When the next record does not fit, the rest of the block is filled with a pad record (a header whose
//                        length makes it exactly cover the remainder) and a new block is claimed.  A remainder of 8 bytes cannot hold a pad record,
//                        so the last record is stretched by 8 bytes instead.  The consumer skips pad records (length % 8 == 7).
//                        Commit, fence and doorbell check stay per record, as in ring_push, so only the claim granularity differs.
// Other: -k producers  -c total records  -s ring MiB  -C producer CPUs (comma list)  -S consumer CPU  -t threads instead of processes
//        -M n  every n records move to a random CPU of the -C list (migration)
//        -r rate  records/s per producer (paced, busy-wait); -f us  with pacing, give up the open block (pad it) if the next record is more
//        than this many microseconds away;  -L  per-record latency (send timestamp in the payload) printed as p50/p99/max.
//        -D  drain mode: producers write everything first (keep -c within the rings' capacity), then only the consumer's drain is timed.
//        -P  consumer MADV_POPULATE_WRITEs its mappings first   -v n  records per ring visit before release (default 64)   -Q  prefetch the next ring's head
//        -O  consumer also decodes (producer, sequence) and counts out-of-order arrivals.
#include "ring.h"
#include <getopt.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/wait.h>

#define MAXR 512
static int consumer_populate, visit = 64, prefetch_next, drain_mode, nprod = 1, nrings = 1, plen = 24, migrate_every, ccpu = 3, pcpu[64], npcpu, blk_lines, use_threads, want_lat, check_order, flush_us = -1;
static uint64_t total = 20000000, rmib = 8, rate;
static char amode = 0;
static const char *path = "/dev/shm/ringpercpu";

typedef struct {
  alignas(128) _Atomic int ready;
  alignas(128) _Atomic int go;
  alignas(128) _Atomic int done;
  struct { uint64_t ring_changes, pad_bytes, blocks; } p[64];
} shared_t;
static shared_t *sh;

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static void pin(int cpu) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); sched_setaffinity(0, sizeof s, &s); }

typedef struct { uint64_t pos, rem; } blk_t;

static inline void wake_if_sleeping(ring_ctl_t *c) {
  atomic_thread_fence(memory_order_seq_cst); // as in ring_push: commit visible before reading `sleeping`
  if (atomic_load_explicit(&c->sleeping, memory_order_relaxed) && atomic_exchange_explicit(&c->sleeping, 0, memory_order_relaxed)) {
    atomic_fetch_add(&c->doorbell, 1); atomic_fetch_add_explicit(&c->wakes_sent, 1, memory_order_relaxed);
    ring_futex(&c->doorbell, FUTEX_WAKE, 1, NULL);
  }
}

// Fill the rest of the block with one pad record so the consumer is not left waiting at a hole.
static void blk_close(ring_t *r, blk_t *b, uint64_t *pad_bytes) {
  if (!b->rem) return;
  uint64_t rem = b->rem; // multiple of 8 and >= 16 by construction
  atomic_store_explicit((_Atomic uint64_t *)(r->data + (b->pos & (r->size - 1))), rem - 8, memory_order_release); // len+1 with len = rem-9
  *pad_bytes += rem; b->pos += rem; b->rem = 0;
  wake_if_sleeping(r->c);
}

static int blk_push(ring_t *r, blk_t *b, const void *rec, uint32_t len, uint64_t *pad_bytes, uint64_t *blocks) {
  ring_ctl_t *c = r->c;
  uint64_t need = ring_need(len);
  for (;;) {
    if (b->rem >= need) {
      uint32_t l = len;
      if (b->rem - need == 8) { l += 8; need += 8; } // a remainder of 8 bytes cannot hold a pad record: stretch this one
      uint8_t *w = r->data + (b->pos & (r->size - 1));
      memcpy(w + 8, rec, len);
      atomic_store_explicit((_Atomic uint64_t *)w, (uint64_t)l + 1, memory_order_release);
      b->pos += need; b->rem -= need;
      wake_if_sleeping(c);
      return 0;
    }
    blk_close(r, b, pad_bytes);
    uint64_t bs = (uint64_t)blk_lines * 64, pos = atomic_load_explicit(&c->reserve, memory_order_relaxed);
    do {
      if (pos + bs - r->tail_cache > r->size) {
        r->tail_cache = atomic_load_explicit(&c->tail, memory_order_acquire);
        if (pos + bs - r->tail_cache > r->size) return -1;
      }
    } while (!atomic_compare_exchange_weak_explicit(&c->reserve, &pos, pos + bs, memory_order_relaxed, memory_order_relaxed));
    b->pos = pos; b->rem = bs; (*blocks)++; // pos is a multiple of 64: the cursor starts at 0 and only moves by multiples of 64
  }
}

static void producer(int id, uint64_t n) {
  if (npcpu && !migrate_every) pin(pcpu[id % npcpu]);
  ring_t rs[MAXR]; blk_t bk[MAXR] = {0};
  for (int i = 0; i < nrings; i++) {
    char p[4200]; snprintf(p, sizeof p, "%s.%d", path, i);
    if (ring_open(&rs[i], p, 5000)) { perror("ring_open"); exit(1); }
  }
  uint8_t rec[512]; memset(rec, 'x', sizeof rec);
  unsigned seed = 12345 + id; int last = -1; uint64_t pad_bytes = 0, blocks = 0, changes = 0;
  atomic_fetch_add(&sh->ready, 1);
  while (!atomic_load(&sh->go)) ring_cpu_relax();
  uint64_t t0 = now_ns(), period = rate ? 1000000000ull / rate : 0;
  for (uint64_t seq = 0; seq < n; seq++) {
    if (migrate_every && npcpu && seq % migrate_every == 0) pin(pcpu[rand_r(&seed) % npcpu]);
    int ri = amode == 'i' ? id % nrings : sched_getcpu() % nrings;
    if (nrings == 1) ri = 0;
    if (last >= 0 && ri != last) { changes++; if (blk_lines) blk_close(&rs[last], &bk[last], &pad_bytes); }
    last = ri;
    if (period) {
      uint64_t due = t0 + seq * period, t = now_ns();
      if (blk_lines && flush_us >= 0 && due > t + (uint64_t)flush_us * 1000) blk_close(&rs[ri], &bk[ri], &pad_bytes); // idle: don't hold the block
      while ((t = now_ns()) < due) ring_cpu_relax();
    }
    memcpy(rec, &(uint32_t){id}, 4); memcpy(rec + 4, &seq, 8);
    if (want_lat) { uint64_t t = now_ns(); memcpy(rec + 12, &t, 8); }
    int rc;
    if (blk_lines) { while ((rc = blk_push(&rs[ri], &bk[ri], rec, plen, &pad_bytes, &blocks)) == -1) ring_cpu_relax(); }
    else { while ((rc = ring_push(&rs[ri], rec, plen)) == -1) ring_cpu_relax(); blocks++; }
    if (rc) { fprintf(stderr, "push rc=%d\n", rc); exit(1); }
  }
  if (blk_lines) for (int i = 0; i < nrings; i++) blk_close(&rs[i], &bk[i], &pad_bytes);
  atomic_fetch_add(&sh->done, 1);
  sh->p[id].ring_changes = changes; sh->p[id].pad_bytes = pad_bytes; sh->p[id].blocks = blocks;
}

static void *thread_main(void *a) { uint64_t *v = a; producer((int)v[0], v[1]); return NULL; }
static int cmp64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }

int main(int argc, char **argv) {
  int o;
  while ((o = getopt(argc, argv, "k:n:a:c:s:l:C:M:S:B:r:f:Ltp:ODPv:Q")) != -1) switch (o) {
    case 'k': nprod = atoi(optarg); break; case 'n': nrings = atoi(optarg); break; case 'a': amode = optarg[0]; break;
    case 'c': total = strtoull(optarg, 0, 10); break; case 's': rmib = strtoull(optarg, 0, 10); break; case 'l': plen = atoi(optarg); break;
    case 'M': migrate_every = atoi(optarg); break; case 'S': ccpu = atoi(optarg); break; case 'B': blk_lines = atoi(optarg); break;
    case 'r': rate = strtoull(optarg, 0, 10); break; case 'f': flush_us = atoi(optarg); break; case 'L': want_lat = 1; break;
    case 't': use_threads = 1; break; case 'p': path = optarg; break; case 'P': consumer_populate = 1; break; case 'v': visit = atoi(optarg); break; case 'Q': prefetch_next = 1; break; case 'D': drain_mode = 1; break; case 'O': check_order = 1; break;
    case 'C': for (char *t = strtok(optarg, ","); t; t = strtok(0, ",")) pcpu[npcpu++] = atoi(t); break;
    default: return 2;
  }
  if (plen < 20 || nrings > MAXR || nprod > 64 || blk_lines < 0) return 2;
  if (!amode) amode = nrings > 1 ? 'c' : 'o';
  sh = mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  pin(ccpu);
  static ring_t rs[MAXR];
  for (int i = 0; i < nrings; i++) {
    char p[4200]; snprintf(p, sizeof p, "%s.%d", path, i); unlink(p);
    if (ring_create(&rs[i], p, rmib << 20)) { perror("ring_create"); return 1; }
  }
  if (consumer_populate) for (int i = 0; i < nrings; i++) madvise(rs[i].data, 2 * rs[i].size, 23); // MADV_POPULATE_WRITE: no first-touch faults in the timed drain
  pid_t pid[64]; pthread_t th[64]; static uint64_t targ[64][2];
  for (int i = 0; i < nprod; i++) {
    uint64_t n = total / nprod + (i < (int)(total % nprod));
    if (use_threads) { targ[i][0] = i; targ[i][1] = n; pthread_create(&th[i], 0, thread_main, targ[i]); }
    else if ((pid[i] = fork()) == 0) { producer(i, n); _exit(0); }
  }
  while (atomic_load(&sh->ready) < nprod) usleep(1000);
  static uint64_t lastseq[64]; static int seen[64];
  uint64_t cap = want_lat ? total : 0, *lat = want_lat ? malloc(cap * sizeof *lat) : NULL, nlat = 0;
  atomic_store(&sh->go, 1);
  if (drain_mode) while (atomic_load(&sh->done) < nprod) usleep(1000); // producers fill the rings first; only the draining is timed
  uint64_t got = 0, padrecs = 0, reordered = 0, batches = 0, t0 = now_ns();
  uint32_t len;
  while (got < total) {
    uint64_t n = 0;
    for (int i = 0; i < nrings; i++) {
      ring_t *q = &rs[i]; uint64_t m = 0; const uint8_t *p;
      if (prefetch_next && nrings > 1) { ring_t *nx = &rs[(i + 1) % nrings]; for (int l = 0; l < 4; l++) __builtin_prefetch(nx->data + ((nx->rtail + 64 * l) & (nx->size - 1)), 0, 0); } // warm the next ring's head while this one is processed
      while (m < (uint64_t)visit && (p = ring_next(q, &len))) {
        m++;
        if ((len & 7) == 7) { padrecs++; continue; } // pad record (block mode)
        got++;
        if (want_lat) { uint64_t ts; memcpy(&ts, p + 12, 8); if (nlat < cap) lat[nlat++] = now_ns() - ts; }
        if (check_order) { uint32_t id; uint64_t seq; memcpy(&id, p, 4); memcpy(&seq, p + 4, 8); if (seen[id] && seq < lastseq[id]) reordered++; else { lastseq[id] = seq; seen[id] = 1; } }
      }
      if (m) { batches++; ring_release(q); n += m; }
    }
    if (!n) ring_cpu_relax();
  }
  uint64_t t1 = now_ns();
  for (int i = 0; i < nrings; i++) ring_release(&rs[i]);
  for (int i = 0; i < nprod; i++) { if (use_threads) pthread_join(th[i], 0); else waitpid(pid[i], 0, 0); }
  uint64_t changes = 0, pads = 0, blocks = 0, bytes = 0;
  for (int i = 0; i < nprod; i++) { changes += sh->p[i].ring_changes; pads += sh->p[i].pad_bytes; blocks += sh->p[i].blocks; }
  for (int i = 0; i < nrings; i++) bytes += rs[i].rtail;
  double s = (t1 - t0) / 1e9;
  printf("%s k=%d rings=%d a=%c B=%d(%dB) M=%d  %.2f Mrec/s  rec/batch=%.1f  rec/claim=%.1f  pad=%.1f%%  ring_changes=%lu",
         use_threads ? "thr" : "proc", nprod, nrings, amode, blk_lines, blk_lines * 64, migrate_every, got / s / 1e6, (double)(got + padrecs) / batches,
         blocks ? (double)got / blocks : 0, bytes ? 100.0 * pads / bytes : 0, (unsigned long)changes);
  if (check_order) printf("  reordered=%.3f%%", 100.0 * reordered / got);
  if (want_lat && nlat) { qsort(lat, nlat, sizeof *lat, cmp64); printf("  lat_us p50=%.1f p99=%.1f max=%.1f", lat[nlat / 2] / 1e3, lat[nlat * 99 / 100] / 1e3, lat[nlat - 1] / 1e3); }
  printf("\n");
  for (int i = 0; i < nrings; i++) { char p[4200]; snprintf(p, sizeof p, "%s.%d", path, i); unlink(p); }
  return 0;
}
