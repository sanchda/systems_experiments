// The "ring" transport: ring.h behind the ingest/egress interfaces of ingest.h.  Include via ingest.h only.
#pragma once
#include <stdlib.h>
#include <unistd.h>
#include "ring.h"
#include "ingest.h"

typedef struct { ring_t r; ring_wait_t wait; uint64_t spin_ns; const char *path; } ring_ingest_t;

static void *ring_ingest_open(const ingest_cfg *c) {
  ring_ingest_t *x = calloc(1, sizeof *x);
  if (ring_create(&x->r, c->arg, c->size)) { free(x); return NULL; }
  x->wait = c->wait == 'z' ? RING_WAIT_SPIN : c->wait == 'h' ? RING_WAIT_HYBRID : RING_WAIT_FUTEX;
  x->spin_ns = c->spin_ns; x->path = c->arg;
  return x;
}
static int ring_ingest_next(void *ctx, imsg_t *m, int max, const _Atomic int *stop) {
  ring_ingest_t *x = ctx;
  for (;;) {
    int n = 0; uint32_t len; const uint8_t *p;
    while (n < max && (p = ring_next(&x->r, &len))) m[n++] = (imsg_t){(const char *)p, len};
    if (n) return n;
    if (!ring_wait(&x->r, x->wait, x->spin_ns, stop) && *stop) return 0;
  }
}
static void ring_ingest_release(void *ctx) { ring_release(&((ring_ingest_t *)ctx)->r); }
static void ring_ingest_stats(void *ctx, FILE *f) {
  ring_ctl_t *c = ((ring_ingest_t *)ctx)->r.c;
  fprintf(f, " ring_dropped=%lu ring_sleeps=%lu ring_doorbells=%lu", (unsigned long)c->dropped, (unsigned long)c->sleeps, (unsigned long)c->wakes_sent);
}
static void ring_ingest_close(void *ctx) { ring_ingest_t *x = ctx; unlink(x->path); ring_close(&x->r); free(x); }

static const ingest_ops ingest_ring = {"ring", ring_ingest_open, ring_ingest_next, ring_ingest_release, ring_ingest_stats, ring_ingest_close};

static void *ring_egress_open(const char *path) {
  ring_t *r = calloc(1, sizeof *r);
  if (ring_open(r, path, 5000)) { free(r); return NULL; }
  return r;
}
static int ring_egress_send(void *ctx, const void *buf, uint32_t n) { return ring_push(ctx, buf, n); }
static void ring_egress_give_up(void *ctx) { ring_note_drop(ctx); }
static void ring_egress_close(void *ctx) { ring_close(ctx); free(ctx); }

static const egress_ops egress_ring = {"ring", ring_egress_open, ring_egress_send, ring_egress_give_up, ring_egress_close};
