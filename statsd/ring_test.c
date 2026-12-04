// Tests for ring.h.  Run: ./ring_test [ring_path]   (exit code 0 = all passed)
//  1. wrap-around: random-size records from 1 and 3 producers through a tiny ring, all three wait modes; content and per-producer order
//  2. drop accounting: producers never wait; the consumer sees exactly the records that were accepted
//  3. two producer processes
//  4. futex wake path: a sleeping consumer is woken promptly, and no wakeup is lost under random producer pauses
//  5. a record that can never fit is rejected
// Producers send a known number of records, so the consumer simply stops after receiving (or being told about) that many.
#include "ring.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <signal.h>

static const char *path = "/dev/shm/ring_test.ring";
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define MAXP 8
#define STAT(x) ((unsigned long)atomic_load(&(x)))

static uint64_t nsnow(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static uint32_t rnd(uint64_t *s) { *s = *s * 6364136223846793005ull + 1442695040888963407ull; return *s >> 33; }

// record = [u64 producer id][u64 seq][filler computed from (id, seq, i)]
static uint8_t filler(uint64_t id, uint64_t q, uint32_t i) { return id * 13 + q * 31 + i * 7; }
static int verify(const uint8_t *b, uint32_t n, uint64_t *id, uint64_t *q) {
  if (n < 16) return 0;
  memcpy(id, b, 8); memcpy(q, b + 8, 8);
  if (*id >= MAXP) return 0;
  for (uint32_t i = 16; i < n; i++) if (b[i] != filler(*id, *q, i)) return 0;
  return b[n] == 0; // trailing NUL
}

typedef struct { ring_t r; uint64_t id, n, accepted; uint32_t maxlen; int drop, pause; } prod_t;
static void *producer(void *a) {
  prod_t *p = a; uint64_t s = 12345 + p->id; uint8_t buf[1024];
  for (uint64_t q = 0; q < p->n; q++) {
    uint32_t n = 16 + rnd(&s) % (p->maxlen - 15);
    memcpy(buf, &p->id, 8); memcpy(buf + 8, &q, 8);
    for (uint32_t i = 16; i < n; i++) buf[i] = filler(p->id, q, i);
    while (ring_push(&p->r, buf, n)) { // full: wait for the consumer, or give up in drop mode
      if (p->drop) { ring_note_drop(&p->r); goto next; }
      ring_cpu_relax();
    }
    p->accepted++;
  next:
    if (p->pause && q % 10 == 0) usleep(rnd(&s) % 300);
  }
  return NULL;
}

// Read until `total` records are accounted for (in drop mode: read + dropped).  Checks content and
// per-producer order: seq strictly increasing, and gap free unless dropping.  seen[id] = records read per producer.
static void consume(ring_t *r, ring_wait_t mode, int drop, uint64_t total, uint64_t seen[MAXP]) {
  uint64_t got = 0, next[MAXP] = {0}, id, q; uint32_t n;
  while (got + (drop ? atomic_load(&r->c->dropped) : 0) < total) {
    const uint8_t *p = ring_next(r, &n);
    if (!p) { ring_wait(r, mode, 20000, NULL); continue; }
    if (!verify(p, n, &id, &q)) { CHECK(0, "corrupt record #%lu len %u", got, n); got++; continue; }
    CHECK(drop ? q >= next[id] : q == next[id], "order: producer %lu q=%lu expected %lu", id, q, next[id]);
    next[id] = q + 1; seen[id]++; got++;
    ring_release(r); // (a real consumer releases per batch; per record is the simplest correct thing)
  }
  ring_release(r);
}

static void run_threads(prod_t *p, int np, uint64_t each, uint32_t maxlen, int drop, int pause, pthread_t *t) {
  for (int i = 0; i < np; i++) {
    CHECK(!ring_open(&p[i].r, path, 1000), "open");
    p[i].id = i; p[i].n = each; p[i].maxlen = maxlen; p[i].drop = drop; p[i].pause = pause;
    pthread_create(&t[i], NULL, producer, &p[i]);
  }
}

static void t_wrap(void) {
  const char *names[] = {"futex", "spin", "hybrid"};
  for (int np = 1; np <= 3; np += 2) for (int m = 0; m < 3; m++) {
    ring_t r; CHECK(!ring_create(&r, path, 4096), "create");
    prod_t p[MAXP] = {0}; pthread_t t[MAXP]; uint64_t each = 300000 / np, seen[MAXP] = {0};
    run_threads(p, np, each, 700, 0, m == 0, t);
    consume(&r, m, 0, each * np, seen);
    for (int i = 0; i < np; i++) { pthread_join(t[i], NULL); CHECK(seen[i] == each, "producer %d: read %lu of %lu", i, seen[i], each); ring_close(&p[i].r); }
    uint64_t laps = r.c->reserve / 4096;
    printf("  wrap/%s/%d producer(s): %lu records, %lu ring-lengths, sleeps=%lu doorbells=%lu\n", names[m], np, each * np, laps, STAT(r.c->sleeps), STAT(r.c->wakes_sent));
    CHECK(laps > 100, "ring did not wrap enough");
    ring_close(&r);
  }
}

static void t_drop(void) {
  ring_t r; CHECK(!ring_create(&r, path, 8192), "create");
  prod_t p[3] = {0}; pthread_t t[3]; uint64_t seen[MAXP] = {0}, acc = 0;
  run_threads(p, 3, 200000, 1000, 1, 0, t);
  consume(&r, RING_WAIT_HYBRID, 1, 600000, seen); // accepted + dropped == attempts
  for (int i = 0; i < 3; i++) { pthread_join(t[i], NULL); CHECK(seen[i] == p[i].accepted, "producer %d: read %lu, accepted %lu", i, seen[i], p[i].accepted); acc += p[i].accepted; ring_close(&p[i].r); }
  unsigned long dropped = STAT(r.c->dropped);
  CHECK(acc + dropped == 600000, "accepted %lu + dropped %lu != 600000", acc, dropped);
  CHECK(dropped > 0, "test never hit a full ring");
  printf("  drop: 600000 attempts, %lu accepted and read, %lu dropped\n", acc, dropped);
  ring_close(&r);
}

static void t_two_processes(void) {
  ring_t r; CHECK(!ring_create(&r, path, 16384), "create");
  pid_t k[2];
  for (int i = 0; i < 2; i++) if ((k[i] = fork()) == 0) { // the children are the producers; they open the file by path
    prod_t p = {0}; if (ring_open(&p.r, path, 2000)) _exit(2);
    p.id = i; p.n = 150000; p.maxlen = 500; producer(&p); _exit(0);
  }
  uint64_t seen[MAXP] = {0};
  consume(&r, RING_WAIT_FUTEX, 0, 300000, seen);
  for (int i = 0; i < 2; i++) { int st; waitpid(k[i], &st, 0); CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child %d failed", i); }
  CHECK(seen[0] == 150000 && seen[1] == 150000, "read %lu + %lu", seen[0], seen[1]);
  printf("  two producer processes: %lu records, sleeps=%lu doorbells=%lu\n", seen[0] + seen[1], STAT(r.c->sleeps), STAT(r.c->wakes_sent));
  ring_close(&r);
}

static void t_wakeup(void) {
  // (a) a producer process idles 100 ms (the consumer sleeps meanwhile), then pushes one record carrying its push time
  ring_t r; CHECK(!ring_create(&r, path, 4096), "create");
  pid_t k = fork();
  if (k == 0) {
    ring_t w; if (ring_open(&w, path, 2000)) _exit(2);
    usleep(100000); uint64_t t = nsnow(); ring_push(&w, &t, 8); _exit(0);
  }
  while (!ring_wait(&r, RING_WAIT_FUTEX, 0, NULL)) ;
  uint32_t n; const uint8_t *p = ring_next(&r, &n);
  uint64_t t1 = nsnow(), t0; memcpy(&t0, p, 8);
  waitpid(k, NULL, 0);
  printf("  wakeup: %lu sleeps, %lu doorbells, wake latency %.1f us\n", STAT(r.c->sleeps), STAT(r.c->wakes_sent), (t1 - t0) / 1e3);
  CHECK(STAT(r.c->sleeps) >= 5, "consumer should sleep repeatedly (10 ms cap) during 100 ms idle");
  CHECK(STAT(r.c->wakes_sent) >= 1, "producer never rang the doorbell");
  CHECK(t1 - t0 < 5000000, "wake latency %.1f us", (t1 - t0) / 1e3);
  ring_close(&r);

  // (b) many sleep/wake cycles with random pauses: a lost wakeup would cost the 10 ms futex timeout each time
  ring_t r2; CHECK(!ring_create(&r2, path, 4096), "create2");
  prod_t pp[2] = {0}; pthread_t th[2]; uint64_t seen[MAXP] = {0}, start = nsnow();
  run_threads(pp, 2, 10000, 200, 0, 1, th);
  consume(&r2, RING_WAIT_FUTEX, 0, 20000, seen);
  double ms = (nsnow() - start) / 1e6;
  for (int i = 0; i < 2; i++) { pthread_join(th[i], NULL); ring_close(&pp[i].r); }
  printf("  wake stress: 20000 records, %lu sleeps, %lu doorbells, %.0f ms\n", STAT(r2.c->sleeps), STAT(r2.c->wakes_sent), ms);
  CHECK(ms < 5000, "took %.0f ms: wakeups look lost", ms);
  ring_close(&r2);
}

static void t_rejects(void) {
  ring_t r, w;
  CHECK(ring_create(&r, path, 3000) == -1, "non power of two accepted");
  CHECK(!ring_create(&r, path, 4096), "create"); CHECK(!ring_open(&w, path, 1000), "open");
  uint8_t big[5000] = {0};
  CHECK(ring_push(&w, big, 4090) == -2, "record that can never fit accepted");
  CHECK(ring_push(&w, big, 4000) == 0, "record that fits rejected");
  CHECK(ring_push(&w, big, 4000) == -1, "push into a full ring did not report full");
  uint32_t n; CHECK(ring_next(&r, &n) && n == 4000, "read back"); ring_release(&r);
  // a record that exactly fills the ring (len = size - 9), twice in a row so the second one starts at a wrapped offset
  for (int i = 0; i < 2; i++) {
    CHECK(ring_push(&w, big, 4096 - 9) == 0, "exact-fit record %d rejected", i);
    CHECK(ring_push(&w, big, 1) == -1, "ring should be full");
    CHECK(ring_next(&r, &n) && n == 4096 - 9, "exact-fit read %d", i); ring_release(&r);
  }
  ring_close(&w); ring_close(&r);
}

int main(int argc, char **argv) {
  if (argc > 1) path = argv[1];
  alarm(180);
  printf("wrap-around, wait modes\n"); t_wrap();
  printf("drop accounting\n"); t_drop();
  printf("two producer processes\n"); t_two_processes();
  printf("wakeup\n"); t_wakeup();
  printf("rejects\n"); t_rejects();
  unlink(path);
  printf(fails ? "FAILED (%d)\n" : "all ring tests passed\n", fails);
  return fails != 0;
}
