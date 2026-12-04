// Pluggable transport between the statsd client and server, for transports that are not sockets.
//
//   server (consumer): ingest_ops   open() creates the endpoint, next() returns a batch of messages, release() recycles the batch
//   client (producer): egress_ops   open() attaches to it, send() delivers one message
//
// A message is what a datagram is for the socket transports: one or more newline-separated metric lines.  Both sides select a
// transport with `-I name:arg`.  To add one, implement the two structs and list them in the tables below.
#pragma once
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { const char *p; uint32_t n; } imsg_t; // p is NUL-terminated at p[n]

typedef struct {
  const char *arg;  // transport-specific (ring: path of the ring file)
  uint64_t size;    // capacity in bytes (ring: power of two)
  char wait;        // r = sleep until signalled, z = spin, h = spin spin_ns then sleep
  uint64_t spin_ns;
} ingest_cfg;

typedef struct {
  const char *name;
  void *(*open)(const ingest_cfg *cfg);                                // NULL on failure
  int (*next)(void *ctx, imsg_t *m, int max, const _Atomic int *stop); // 1..max messages, or 0 if *stop was set; blocks per cfg.wait
  void (*release)(void *ctx);                                          // the messages of the last next() may now be overwritten
  void (*stats)(void *ctx, FILE *f);                                   // print " key=value" counters
  void (*close)(void *ctx);
} ingest_ops;

typedef struct {
  const char *name;
  void *(*open)(const char *arg);                       // NULL on failure
  int (*send)(void *ctx, const void *buf, uint32_t n);  // 0 ok, -1 full right now, -2 can never fit
  void (*give_up)(void *ctx);                           // the caller drops a message instead of retrying (loss accounting)
  void (*close)(void *ctx);
} egress_ops;

#include "ingest_ring.h"

static const ingest_ops *const INGEST_TABLE[] = {&ingest_ring, NULL};
// "null": discards everything.  Measures the load generator alone, so its cost can be subtracted from the real transports.
static void *null_open(const char *arg) { return (void *)1; }
static int null_send(void *ctx, const void *buf, uint32_t n) { return 0; }
static void null_noop(void *ctx) {}
static const egress_ops egress_null = {"null", null_open, null_send, null_noop, null_noop};

static const egress_ops *const EGRESS_TABLE[] = {&egress_ring, &egress_null, NULL};

static inline const ingest_ops *ingest_find(const char *name) { for (int i = 0; INGEST_TABLE[i]; i++) if (!strcmp(INGEST_TABLE[i]->name, name)) return INGEST_TABLE[i]; return NULL; }
static inline const egress_ops *egress_find(const char *name) { for (int i = 0; EGRESS_TABLE[i]; i++) if (!strcmp(EGRESS_TABLE[i]->name, name)) return EGRESS_TABLE[i]; return NULL; }
