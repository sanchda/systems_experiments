// A statsd client: generates ~60 byte metrics and ships them.
//   -u        unix datagram instead of UDP
//   -n N      total metrics (default 1e6)
//   -b bytes  pack metrics into datagrams up to this size (default: one metric per datagram)
//   -r rate   target metrics/s across all threads (default: flat out)
//   -c k      k threads, each with its own socket (= its own flow / source port)
//   -P p      UDS: thread i sends to path i % p
//   -N        non-blocking sends (EAGAIN = drop at the client)
//   -C cpu    pin thread i to cpu+i (-c with -Z z: cpu+i*z)
//   -q        sample SIOCOUTQ (bytes charged to this socket) peak
//   -Q        tag each metric with thread, a per-thread sequence number and send time (packed per -b, else one per datagram):
//             "web.request.count:1|c|#s:<thr>,q:<seq>,t:<CLOCK_MONOTONIC ns>"
//   -I null:x    generate metrics and send them nowhere (the cost of the load generator itself)
//   -I name:arg  send through a non-socket transport (see ingest.h), e.g. -I ring:/dev/shm/statsd.ring (server must be started first;
//             -c k opens k producers on the same ring).  Without -N a full ring is waited out (backpressure: the pacer falls behind); with -N the message is
//             dropped and counted in eagain_metrics and in the ring's control block.
//   -y        sleeping pacer: nanosleep to the due time instead of spinning (cheap, but wake-up jitter ~50-100 us; use with -B)
//   -B n      with -r: pace in bursts, only wait once every n sends (the n sends in between go out back to back)
//   -L file   log pacer stalls: sends issued >50us after their scheduled time (t_abs thread late_ns)
#include "common.h"
#include <sys/ioctl.h>
#include <linux/sockios.h>
#include "ingest.h"

static int sleepy, burst = 1, qseq, uds, batch, nthr = 1, npath = 1, nb, cpu0 = -1, stride = 1, sampleq;
static uint64_t total = 1000000;
static double rate;
static const char *latef;
static const egress_ops *eg; static const char *eg_arg;
#define POOL 4096
static char pool[POOL][96];
static int plen[POOL];

typedef struct { int id; pthread_t t; uint64_t sent, dg, eagain, outq, ns, latemax, nlate, *ev; size_t nev; } thr_t;
#define MAXEV (1 << 20)

static void *run(void *arg) {
  thr_t *t = arg;
  pin(cpu0 < 0 ? -1 : cpu0 + t->id * stride);
  int fd = -1; void *ectx = NULL;
  if (eg) { if (!(ectx = eg->open(eg_arg))) DIE("egress open %s", eg_arg); }
  else {
    addr_t a; socklen_t al = mkaddr(&a, uds, t->id % npath);
    fd = socket(uds ? AF_UNIX : AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) DIE("socket");
    if (connect(fd, &a.sa, al)) DIE("connect");
  }
  uint64_t n = total / nthr, k = 0, t0 = now(CLOCK_MONOTONIC);
  double per = rate > 0 ? 1e9 * nthr / rate : 0;
  static _Thread_local char buf[65536];
  int cap = batch ? batch : 1;
  while (k < n) {
    if (per && (t->dg % burst) == 0) { // pace first, so the send-time stamps below are taken when the metrics are actually sent
      uint64_t due = t0 + (uint64_t)(per * k), tn;
      if (sleepy) { struct timespec ts = {due / 1000000000ull, due % 1000000000ull}; clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL); tn = now(CLOCK_MONOTONIC); }
      else while ((tn = now(CLOCK_MONOTONIC)) < due) ring_cpu_relax();
      uint64_t late = tn > due ? tn - due : 0;
      if (late > t->latemax) t->latemax = late;
      if (late > 50000) { t->nlate++; if (t->ev && t->nev < MAXEV) { t->ev[2 * t->nev] = tn; t->ev[2 * t->nev++ + 1] = late; } }
    }
    int len = 0; uint64_t k0 = k;
    do {
      int i = (t->id * 7919 + k) % POOL;
      if (qseq) { // tagged metric, packed up to cap bytes (-b) or one per datagram
        char line[128]; int ll = sprintf(line, "web.request.count:1|c|#s:%d,q:%lu,t:%lu\n", t->id, k, now(CLOCK_MONOTONIC));
        if (len && len + ll > cap) break;
        memcpy(buf + len, line, ll); len += ll; k++; continue;
      }
      if (len && len + plen[i] > cap) break;
      memcpy(buf + len, pool[i], plen[i]); len += plen[i]; k++;
    } while (k < n && batch);
    int bad;
    if (eg) {
      uint64_t w0 = 0; // full: wait for the server to drain (backpressure); -2 = can never fit
      for (unsigned spin = 0; (bad = eg->send(ectx, buf, len)) == -1 && !nb; spin++) {
        ring_cpu_relax();
        if ((spin & 4095) == 4095) { uint64_t tn = now(CLOCK_MONOTONIC); if (!w0) w0 = tn; else if (tn - w0 > 5000000000ull) DIE("ring full for 5 s: is the server running?"); }
      }
      if (bad == -2) DIE("record of %d bytes can never fit in the ring", len);
      if (bad) { eg->give_up(ectx); errno = EAGAIN; }
    } else bad = send(fd, buf, len, nb ? MSG_DONTWAIT : 0) < 0;
    if (bad) {
      if (errno == EAGAIN) { t->eagain += k - k0; continue; } // metrics lost
      if (errno == ECONNREFUSED) { t->eagain += k - k0; continue; } // UDP: no listener yet
      DIE("send");
    }
    t->sent += k - k0; t->dg++;
    if (sampleq && (t->dg & 63) == 0) {
      int q; if (!ioctl(fd, SIOCOUTQ, &q) && (uint64_t)q > t->outq) t->outq = q;
    }
  }
  t->ns = now(CLOCK_MONOTONIC) - t0;
  if (eg) eg->close(ectx); else close(fd);
  return NULL;
}

int main(int argc, char **argv) {
  for (int o; (o = getopt(argc, argv, "un:b:r:c:P:NC:Z:qL:QI:yB:")) != -1;) switch (o) {
    case 'u': uds = 1; break;              case 'n': total = strtod(optarg, 0); break;
    case 'b': batch = atoi(optarg); break; case 'r': rate = strtod(optarg, 0); break;
    case 'c': nthr = atoi(optarg); break;  case 'P': npath = atoi(optarg); break;
    case 'N': nb = 1; break;               case 'C': cpu0 = atoi(optarg); break;
    case 'Z': stride = atoi(optarg); break; case 'q': sampleq = 1; break;
    case 'L': latef = optarg; break;
    case 'Q': qseq = 1; break;
    case 'y': sleepy = 1; break;           case 'B': burst = atoi(optarg); break;
    case 'I': { char *k = strchr(optarg, ':'); if (!k) { fprintf(stderr, "-I name:arg\n"); return 2; } *k = 0; eg_arg = k + 1; if (!(eg = egress_find(optarg))) { fprintf(stderr, "unknown transport %s\n", optarg); return 2; } break; }
    default: return 2;
  }
  uint64_t lsum = 0;
  for (int i = 0; i < POOL; i++) lsum += plen[i] = metric(pool[i], i);
  thr_t *T = calloc(nthr, sizeof *T);
  for (int i = 0; i < nthr; i++) { T[i].id = i; if (latef) T[i].ev = malloc(MAXEV * 16); pthread_create(&T[i].t, NULL, run, &T[i]); }
  uint64_t s = 0, d = 0, e = 0, q = 0, ns = 0, lm = 0, nl = 0;
  for (int i = 0; i < nthr; i++) {
    pthread_join(T[i].t, NULL);
    s += T[i].sent; d += T[i].dg; e += T[i].eagain;
    if (T[i].outq > q) q = T[i].outq;
    if (T[i].ns > ns) ns = T[i].ns;
    if (T[i].latemax > lm) lm = T[i].latemax;
    nl += T[i].nlate;
  }
  if (latef) {
    FILE *f = fopen(latef, "w");
    for (int i = 0; i < nthr; i++) for (size_t j = 0; j < T[i].nev; j++) fprintf(f, "%lu %d %lu\n", T[i].ev[2 * j], i, T[i].ev[2 * j + 1]);
    fclose(f);
  }
  printf("cli metrics=%lu dgrams=%lu eagain_metrics=%lu secs=%.3f metric_per_s=%.0f dgram_per_s=%.0f avg_line=%.1f",
         s, d, e, ns / 1e9, s / (ns / 1e9), d / (ns / 1e9), (double)lsum / POOL);
  if (sampleq) printf(" outq_peak=%lu", q);
  if (rate > 0) printf(" pace_late_max_us=%.1f sends_late_50us=%lu", lm / 1e3, nl);
  printf("\n");
  return 0;
}
