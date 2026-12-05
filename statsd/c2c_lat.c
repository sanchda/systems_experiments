// Core-to-core cache-line transfer latency: two threads ping-pong one atomic word; prints ns per one-way hand-off for every CPU pair.
// A bare-hardware yardstick for the ring's per-record reserve cost (todo.md item 1/3).
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static alignas(128) _Atomic unsigned word;
static int cpu_a, cpu_b, iters = 2000000;
static void pin(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof s, &s); }
static void *peer(void *x) { (void)x; pin(cpu_b); for (int i = 0; i < iters; i++) { while (atomic_load_explicit(&word, memory_order_acquire) != 2u * i + 1); atomic_store_explicit(&word, 2u * i + 2, memory_order_release); } return 0; }
int main(int argc, char **argv) {
  int n = argc > 1 ? atoi(argv[1]) : 8; printf("one-way ns, row=cpu_a col=cpu_b\n    ");
  for (int b = 0; b < n; b++) printf("%6d", b); puts("");
  for (int a = 0; a < n; a++) { printf("%3d:", a); for (int b = 0; b < n; b++) {
    if (a == b) { printf("%6s", "-"); continue; }
    cpu_a = a; cpu_b = b; atomic_store(&word, 0); pthread_t t; pthread_create(&t, 0, peer, 0); pin(a);
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < iters; i++) { atomic_store_explicit(&word, 2u * i + 1, memory_order_release); while (atomic_load_explicit(&word, memory_order_acquire) != 2u * i + 2); }
    clock_gettime(CLOCK_MONOTONIC, &t1); pthread_join(t, 0);
    printf("%6.0f", ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / iters / 2); fflush(stdout); } puts(""); }
}
