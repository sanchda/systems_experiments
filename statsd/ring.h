// A multi-producer / single-consumer byte ring in a shared file.
//
// File layout:  [0, 4096) control block (ring_ctl_t) | [4096, 4096+size) data.  `size` is a power of two, a multiple of 4096.
//
// Double mapping: the data area is mapped TWICE back to back, so the 2*size bytes at `data` alias the ring twice.  A record that
// crosses the end of the ring is still contiguous in memory: neither side handles wrap-around, and the consumer gets pointers
// straight into the ring (zero copy).
//
// Cursors (`reserve`, `tail`) are free-running 64-bit byte counts, never reduced modulo size, so used = reserve - tail.
//
// Record: [u64 header][payload][0 byte][pad to 8].   header = len + 1.   total = align8(8 + len + 1).
//   The ring is all zeros wherever nobody has committed a record: it starts zeroed, and the consumer zeroes space again before it
//   gives it back.  So a zero header means "not committed yet", any other value is a committed record, and the byte after the
//   payload is already the terminating 0.  (Without the clearing, a slot recycled from the previous lap could hold old payload
//   bytes that happen to look like a header.)
//
// Producer, to push a record:
//   1. reserve: CAS `reserve` from r to r+need, after checking r+need-tail <= size.  The bytes [r, r+need) are now ours alone.
//      (Not fetch_add: it cannot refuse.  On a full ring it would claim space that is then never written, so the free-space
//      check and the claim must be one atomic step.)
//   2. fill the payload.
//   3. commit: store the header with RELEASE.  This one store publishes the record, so producers may finish in any order.
// Consumer: load the header at its cursor with ACQUIRE; if it is nonzero the record is committed and its payload is visible.
//   Otherwise stop, even if later records are already committed.  After a batch, zero the consumed bytes, then store `tail` with
//   RELEASE to give the space back (producers read it with ACQUIRE).
//
// Sleeping.  The futex is a slow path.  The consumer sleeps on `doorbell` only after draining; a producer makes a syscall only
// if the consumer said it is sleeping:
//     consumer:  sleeping = 1; fence(seq_cst); d = doorbell; if (record committed) { sleeping = 0; return; } futex_wait(doorbell, d)
//     producer:  commit; fence(seq_cst); if (sleeping && exchange(sleeping, 0)) { doorbell++; futex_wake(doorbell) }
// Dekker-style: with the two fences, at least one side sees the other's store, so a wakeup cannot be lost.  If the doorbell
// changes between the consumer reading it and sleeping, the kernel refuses to sleep.  The exchange makes exactly one producer
// ring the doorbell per sleep.
//
// Not handled: a producer dying between reserve and commit leaves a hole the consumer waits at forever; several consumers.
#pragma once
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define RING_MAGIC 0x31474e5253445453ull // "STDSRNG1": written last, tells an opener the creator finished initialising
#define RING_PAGE 4096

#if defined(__x86_64__)
#define ring_cpu_relax() __builtin_ia32_pause()
#elif defined(__aarch64__)
#define ring_cpu_relax() __asm__ volatile("yield")
#else
#define ring_cpu_relax() ((void)0)
#endif

// Each group sits on its own cache line(s) so that writers of one group do not disturb readers of another.
typedef struct {
  alignas(128) _Atomic uint64_t magic;
  uint64_t size;
  alignas(128) _Atomic uint64_t reserve; // producers: next byte to hand out
  _Atomic uint64_t dropped;              // records producers gave up on (ring_note_drop)
  alignas(128) _Atomic uint64_t tail;    // consumer: everything before this may be reused
  alignas(128) _Atomic uint32_t doorbell; // the futex word
  _Atomic uint32_t sleeping;              // 1 while the consumer is (about to be) in futex_wait
  _Atomic uint64_t sleeps, wakes_sent;    // statistics
} ring_ctl_t;

typedef struct {
  ring_ctl_t *c;
  uint8_t *data;       // 2*size bytes
  uint64_t size;
  int fd;
  uint64_t tail_cache; // producer: last tail seen.  One ring_t per producing thread; never share a handle.
  uint64_t rtail;      // consumer: private cursor, ahead of c->tail until ring_release
} ring_t;

static inline uint64_t ring_need(uint32_t len) { return (8 + (uint64_t)len + 1 + 7) & ~7ull; }

static inline long ring_futex(_Atomic uint32_t *word, int op, uint32_t val, const struct timespec *timeout) {
  return syscall(SYS_futex, word, op, val, timeout, NULL, 0); // not FUTEX_PRIVATE: the word is shared between processes
}

// Map the data area of the file twice, back to back.
static inline uint8_t *ring_map(int fd, uint64_t size) {
  uint8_t *base = mmap(NULL, 2 * size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); // reserve 2*size of address space
  if (base == MAP_FAILED) return NULL;
  for (int i = 0; i < 2; i++)
    if (mmap(base + i * size, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, RING_PAGE) == MAP_FAILED) return NULL;
  return base;
}

// Consumer: create the ring.  Returns 0 or -1.  The file is built under a temporary name and renamed into place, so a producer
// never sees a half-built file and one still attached to a previous ring of the same name keeps its own (old) file.
static inline int ring_create(ring_t *r, const char *path, uint64_t size) {
  if (size < RING_PAGE || (size & (size - 1))) return -1; // power of two, at least one page
  char tmp[4096]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
  int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (fd < 0 || posix_fallocate(fd, 0, RING_PAGE + size)) return -1; // fallocate, not ftruncate: a full disk fails here, not as SIGBUS later
  ring_ctl_t *c = mmap(NULL, RING_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  uint8_t *data = ring_map(fd, size);
  if (c == MAP_FAILED || !data) return -1;
  c->size = size;
  atomic_store_explicit(&c->magic, RING_MAGIC, memory_order_release);
  if (rename(tmp, path)) return -1;
  *r = (ring_t){.c = c, .data = data, .size = size, .fd = fd};
  return 0;
}

// Producer: wait up to timeout_ms for the consumer to create the ring, then map it.  Any number of producers may open it.
static inline int ring_open(ring_t *r, const char *path, int timeout_ms) {
  for (int ms = 0; ms <= timeout_ms; ms++) {
    struct stat st;
    int fd = open(path, O_RDWR);
    if (fd >= 0 && !fstat(fd, &st) && st.st_size >= RING_PAGE) { // (before the consumer's ftruncate the file is empty)
      ring_ctl_t *c = mmap(NULL, RING_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (c == MAP_FAILED) return -1;
      if (atomic_load_explicit(&c->magic, memory_order_acquire) == RING_MAGIC) {
        uint8_t *data = ring_map(fd, c->size);
        if (!data) return -1;
        *r = (ring_t){.c = c, .data = data, .size = c->size, .fd = fd};
        return 0;
      }
      munmap(c, RING_PAGE);
    }
    if (fd >= 0) close(fd);
    usleep(1000);
  }
  errno = ETIMEDOUT;
  return -1;
}

static inline void ring_close(ring_t *r) {
  munmap(r->data, 2 * r->size); munmap(r->c, RING_PAGE); close(r->fd);
}

// ---------------- producer ----------------

// Append one record.  Returns 0, -1 if the ring is full right now, -2 if the record can never fit.  Never blocks.  Callable from
// many producers at once, each with its own ring_t.
static inline int ring_push(ring_t *r, const void *p, uint32_t len) {
  ring_ctl_t *c = r->c;
  uint64_t need = ring_need(len);
  if (need > r->size) return -2;
  uint64_t pos = atomic_load_explicit(&c->reserve, memory_order_relaxed);
  do { // reserve [pos, pos+need); on CAS failure pos is reloaded
    if (pos + need - r->tail_cache > r->size) {
      r->tail_cache = atomic_load_explicit(&c->tail, memory_order_acquire); // pairs with the consumer's release store
      if (pos + need - r->tail_cache > r->size) return -1;
    }
  } while (!atomic_compare_exchange_weak_explicit(&c->reserve, &pos, pos + need, memory_order_relaxed, memory_order_relaxed));

  uint8_t *w = r->data + (pos & (r->size - 1)); // contiguous even across the end of the ring
  memcpy(w + 8, p, len); // (the byte after it is still zero from the last clearing: that is the terminating 0)
  atomic_store_explicit((_Atomic uint64_t *)w, (uint64_t)len + 1, memory_order_release); // commit

  atomic_thread_fence(memory_order_seq_cst); // commit must be visible before we read `sleeping` (Dekker, see top)
  if (atomic_load_explicit(&c->sleeping, memory_order_relaxed) && atomic_exchange_explicit(&c->sleeping, 0, memory_order_relaxed)) {
    atomic_fetch_add(&c->doorbell, 1);
    atomic_fetch_add_explicit(&c->wakes_sent, 1, memory_order_relaxed);
    ring_futex(&c->doorbell, FUTEX_WAKE, 1, NULL);
  }
  return 0;
}

// Call when giving up on a record that ring_push refused.
static inline void ring_note_drop(ring_t *r) { atomic_fetch_add_explicit(&r->c->dropped, 1, memory_order_relaxed); }

// ---------------- consumer ----------------

// Is the record at the consumer cursor committed?  Stores its header in *h.
static inline int ring_committed(const ring_t *r, uint64_t *h) {
  *h = atomic_load_explicit((_Atomic uint64_t *)(r->data + (r->rtail & (r->size - 1))), memory_order_acquire);
  return *h != 0;
}

// Next committed record, or NULL.  The pointer points into the ring and stays valid until ring_release().
static inline const uint8_t *ring_next(ring_t *r, uint32_t *len) {
  uint64_t h;
  if (!ring_committed(r, &h)) return NULL;
  const uint8_t *p = r->data + (r->rtail & (r->size - 1)) + 8;
  *len = (uint32_t)(h - 1);
  r->rtail += ring_need(*len);
  return p;
}

// Give everything returned by ring_next() back to the producers: clear it, then move `tail`.
static inline void ring_release(ring_t *r) {
  uint64_t tail = atomic_load_explicit(&r->c->tail, memory_order_relaxed);
  if (r->rtail == tail) return; // nothing consumed: don't touch the line producers poll
  memset(r->data + (tail & (r->size - 1)), 0, r->rtail - tail); // contiguous even across the end of the ring
  atomic_store_explicit(&r->c->tail, r->rtail, memory_order_release);
}

typedef enum { RING_WAIT_FUTEX, RING_WAIT_SPIN, RING_WAIT_HYBRID } ring_wait_t;

// Wait until a record is committed (returns 1) or *stop is set (returns 0; the futex sleep is capped at 10 ms to notice it).
// FUTEX sleeps at once, SPIN never sleeps, HYBRID spins for spin_ns and then sleeps.
static inline int ring_wait(ring_t *r, ring_wait_t mode, uint64_t spin_ns, const _Atomic int *stop) {
  ring_ctl_t *c = r->c;
  uint64_t h;
  ring_release(r); // never sleep while holding space a producer may be waiting for
  struct timespec t0, t;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  for (unsigned i = 0; mode != RING_WAIT_FUTEX; i++) {
    if (ring_committed(r, &h)) return 1;
    if ((i & 255) == 255) { // the slow checks only every 256th turn
      if (stop && atomic_load_explicit(stop, memory_order_relaxed)) return 0;
      clock_gettime(CLOCK_MONOTONIC, &t);
      if (mode == RING_WAIT_HYBRID && (t.tv_sec - t0.tv_sec) * 1000000000ll + (t.tv_nsec - t0.tv_nsec) > (long long)spin_ns) break;
    }
    ring_cpu_relax();
  }
  atomic_store(&c->sleeping, 1);
  atomic_thread_fence(memory_order_seq_cst); // announce before the re-check below: the mirror of the producer's fence
  uint32_t d = atomic_load(&c->doorbell);
  if (!ring_committed(r, &h)) { // re-check after announcing: a producer may have committed just before it could see `sleeping`
    struct timespec to = {0, 10 * 1000 * 1000};
    atomic_fetch_add_explicit(&c->sleeps, 1, memory_order_relaxed);
    ring_futex(&c->doorbell, FUTEX_WAIT, d, &to); // returns at once if the doorbell already changed
  }
  atomic_store_explicit(&c->sleeping, 0, memory_order_relaxed);
  return ring_committed(r, &h);
}
