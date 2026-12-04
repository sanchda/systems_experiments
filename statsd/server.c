// A statsd server that does (almost) nothing.
//   -u        unix datagram instead of UDP 127.0.0.1:8125
//   -m        count newlines (metrics) instead of pure discard
//   -R n      n sockets: UDP -> SO_REUSEPORT group, UDS -> n paths
//   -T t      t threads blocking on each socket
//   -B        UDP only: attach CBPF that steers by cpu % n
//   -M v      recvmmsg with vlen v (default: recvmsg, one per syscall)
//   -s bytes  SO_RCVBUF
//   -S ms     stall this long before the first read (fill experiment)
//   -w        record wait time = recv time - SO_TIMESTAMPNS enqueue time
//   -q k      sample SO_MEMINFO rmem_alloc every k reads (-o file: dump series)
//   -C cpu    pin thread i to cpu+i
//   -i ms     exit after this long without traffic (default 1000)
//   -E n      exit once n metrics have been counted (needs -m), without waiting out -i
//   -Q file   parse client -Q tags (#s:thr,q:seq,t:send_ns); write one line per run of missing sequence numbers:
//             thr first_lost_seq n_lost prev_recv_ns next_recv_ns prev_send_ns next_send_ns   (all ns CLOCK_MONOTONIC; recv = server time after recvmsg returns)
//   -W mode   wait mechanism: r recv (default), p poll, s select, e epoll LT (wait before each read),
//             d epoll LT drain-to-EAGAIN, E epoll ET drain-to-EAGAIN (Go/tokio style), z epoll_wait(timeout 0) spin
//   -I name:arg  non-socket ingest transport (see ingest.h), e.g. -I ring:/dev/shm/statsd.ring.  No socket is opened.
//             -s then sets the transport capacity in bytes (ring: power of two), -W r|z|h picks how the server waits
//             (r sleep on a futex until the client rings the doorbell, z spin, h spin -H us then sleep), one server (consumer) thread; any number of client threads/processes may produce.
//   -H us     hybrid wait: spin this long before sleeping (default 50)
//   -P        busy-poll (MSG_DONTWAIT spin) instead of blocking
// Series (-o) rows: t_ns rmem_alloc sk_drops last_wait_ns thread_cpu_ns
#include "common.h"
#include <linux/filter.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <linux/sock_diag.h>
#include "ingest.h"

#define BUF 65536
#define MAXV 64

static char wmode = 'r';
static int poll_, uds, count, nsock = 1, nthr = 1, cbpf, vlen = 1, rcvbuf, stall, wait_ts, qk, cpu0 = -1, idle = 1000;
static const char *qout, *seqout;
static const ingest_ops *ing; static const char *ing_arg; static void *ing_ctx; static uint64_t spin_us = 50;
static int tm_fd = -1, ton_fd = -1; static uint64_t tm_thresh; // ftrace stop-on-stall: env TRACE_STALL_US
// -Q sequence tracking, shared across threads' sockets only if one thread reads a given client stream.
#define MAXSTREAM 16
typedef struct { uint64_t next, rx, lost, runs, reorder, prev_rt, prev_st; int seen; } stream_t;
typedef struct { uint64_t thr, first, n, prt, nrt, pst, nst; } lossev_t;
static atomic_int stop;
static uint64_t exit_metrics; // -E n: exit once this many metrics have been counted (needs -m)

typedef struct {
  int fd, sock, cpu;
  pthread_t t;
  _Atomic uint64_t dg;
  uint64_t bytes, metrics, calls, qmax, qsum, qn;
  uint64_t *qs; size_t qcap, qlen, lastwait;
  unsigned long long ss[3]; // /proc/thread-self/schedstat at exit: on-cpu ns, runqueue-wait ns, timeslices // (t, rmem, drops, wait) series
  hist_t wait, lat; // wait: queue time from SO_TIMESTAMPNS; lat: receive time minus the client's send tag (-Q)
  stream_t st[MAXSTREAM]; lossev_t *ev; size_t nev, evcap; uint64_t *stall; size_t nstall, stallcap, lastrx; int ssfd; uint64_t cache[4], ncall; // cache: t, oncpu, runq
} thr_t;

static void tsig(int s) { (void)s; atomic_store(&stop, 1); }

static uint64_t meminfo(int fd, int k) {
  uint32_t m[SK_MEMINFO_VARS] = {0}; socklen_t l = sizeof m;
  return getsockopt(fd, SOL_SOCKET, SO_MEMINFO, m, &l) ? 0 : m[k];
}

static void schedstat(thr_t *t, uint64_t *o) { // o: now, oncpu_ns, runq_ns
  char b[96]; o[0] = now(CLOCK_MONOTONIC); o[1] = o[2] = 0;
  if (t->ssfd <= 0) t->ssfd = open("/proc/thread-self/schedstat", O_RDONLY);
  ssize_t n = t->ssfd > 0 ? pread(t->ssfd, b, sizeof b - 1, 0) : -1;
  if (n > 0) { b[n] = 0; sscanf(b, "%lu %lu", &o[1], &o[2]); }
}

static void track(thr_t *t, const char *b, size_t n, uint64_t rt) {
  for (const char *p = b, *e = b + n; p < e;) {
    const char *nl = memchr(p, '\n', e - p), *x = memmem(p, (nl ? nl : e) - p, "#s:", 3);
    unsigned thr; unsigned long q, st;
    if (x && sscanf(x, "#s:%u,q:%lu,t:%lu", &thr, &q, &st) == 3 && thr < MAXSTREAM) {
      stream_t *s = &t->st[thr];
      if (t->lastrx && rt - t->lastrx > 200000) { // stall between two receives > 200us: t_end, recv gap, send gap of the two datagrams, queue wait of this one
        uint64_t c[3]; schedstat(t, c);
        if (tm_thresh && rt - t->lastrx > tm_thresh && ton_fd >= 0) {
          char m[96]; int l = snprintf(m, sizeof m, "STALL recv_gap_ns=%lu\n", (unsigned long)(rt - t->lastrx));
          if (write(tm_fd, m, l) < 0) {}
          if (write(ton_fd, "0", 1) < 0) {} ton_fd = -1; // stop tracing at first stall
        }
        if (t->nstall + 8 > t->stallcap) t->stall = realloc(t->stall, (t->stallcap = t->stallcap ? 2 * t->stallcap : 1 << 14) * 8);
        t->stall[t->nstall++] = rt; t->stall[t->nstall++] = rt - t->lastrx;
        t->stall[t->nstall++] = s->seen ? st - s->prev_st : 0; t->stall[t->nstall++] = rt - st;
        // scheduler time since the last periodic sample (<= 64 receives before the stall): wall, on-cpu, runqueue-wait
        t->stall[t->nstall++] = c[0] - t->cache[0]; t->stall[t->nstall++] = c[1] - t->cache[1]; t->stall[t->nstall++] = c[2] - t->cache[2]; t->stall[t->nstall++] = 0;
      }
      t->lastrx = rt;
      if ((++t->ncall & 63) == 0) schedstat(t, t->cache);
      if (s->seen && q > s->next) {
        s->lost += q - s->next; s->runs++;
        if (t->nev == t->evcap) t->ev = realloc(t->ev, (t->evcap = t->evcap ? 2 * t->evcap : 1 << 16) * sizeof *t->ev);
        t->ev[t->nev++] = (lossev_t){thr, s->next, q - s->next, s->prev_rt, rt, s->prev_st, st};
      } else if (s->seen && q < s->next) s->reorder++;
      if (!s->seen || q >= s->next) s->next = q + 1;
      s->seen = 1; s->rx++; s->prev_rt = rt; s->prev_st = st;
      if (rt > st) hadd(&t->lat, rt - st);
    }
    if (!nl) break;
    p = nl + 1;
  }
}

// Per-message work shared by every transport: byte count, -Q sequence tracking, metric count.
static void handle_buf(thr_t *t, const char *b, size_t n) {
  t->bytes += n;
  if (seqout) track(t, b, n, now(CLOCK_MONOTONIC));
  if (count) for (const char *p = b, *e = b + n; (p = memchr(p, '\n', e - p)); p++) t->metrics++;
}

static void handle(thr_t *t, struct msghdr *h, char *b, size_t n, uint64_t rt) {
  handle_buf(t, b, n);
  for (struct cmsghdr *c = CMSG_FIRSTHDR(h); c; c = CMSG_NXTHDR(h, c)) {
    if (c->cmsg_level != SOL_SOCKET) continue;
    if (c->cmsg_type == SO_TIMESTAMPNS) {
      struct timespec ts; memcpy(&ts, CMSG_DATA(c), sizeof ts);
      uint64_t et = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
      hadd(&t->wait, t->lastwait = rt > et ? rt - et : 0);
    }
  }
}

static void sample_q(thr_t *t, uint64_t t0) {
  uint32_t m[SK_MEMINFO_VARS] = {0}; socklen_t l = sizeof m;
  getsockopt(t->fd, SOL_SOCKET, SO_MEMINFO, m, &l);
  uint64_t r = m[SK_MEMINFO_RMEM_ALLOC];
  if (r > t->qmax) t->qmax = r;
  t->qsum += r; t->qn++;
  if (t->qs && t->qlen + 5 <= t->qcap) {
    uint64_t *q = t->qs + t->qlen; t->qlen += 5;
    q[0] = now(CLOCK_MONOTONIC); // absolute, to line up with client -L
    q[1] = r; q[2] = m[SK_MEMINFO_DROPS]; q[3] = t->lastwait; q[4] = now(CLOCK_THREAD_CPUTIME_ID);
  }
}

// Receive loop for a pluggable ingest transport (ingest.h): fetch a batch, process it, hand the space back.
static void *run_ingest(thr_t *t) {
  imsg_t m[MAXV];
  while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
    int n = ing->next(ing_ctx, m, MAXV, &stop);
    if (n <= 0) continue;
    t->calls++;
    for (int i = 0; i < n; i++) handle_buf(t, m[i].p, m[i].n);
    atomic_fetch_add_explicit(&t->dg, n, memory_order_relaxed);
    ing->release(ing_ctx);
  }
  FILE *f = fopen("/proc/thread-self/schedstat", "r");
  if (f) { if (fscanf(f, "%llu %llu %llu", &t->ss[0], &t->ss[1], &t->ss[2]) != 3) t->ss[1] = 0; fclose(f); }
  return NULL;
}

static void *run(void *arg) {
  thr_t *t = arg;
  pin(t->cpu);
  if (ing) return run_ingest(t);
  char (*bufs)[BUF] = malloc(MAXV * BUF), (*cms)[256] = malloc(MAXV * 256);
  struct iovec iov[MAXV]; struct mmsghdr mm[MAXV];
  for (int i = 0; i < MAXV; i++) {
    iov[i] = (struct iovec){bufs[i], BUF};
    mm[i].msg_hdr = (struct msghdr){.msg_iov = &iov[i], .msg_iovlen = 1};
  }
  int ep = -1, ready = 0;
  if (strchr("edEz", wmode)) { // 'E' is edge-triggered; the rest are level-triggered
    ep = epoll_create1(0); struct epoll_event e = {.events = EPOLLIN | (wmode == 'E' ? EPOLLET : 0), .data.fd = t->fd};
    epoll_ctl(ep, EPOLL_CTL_ADD, t->fd, &e);
  }
  uint64_t t0 = now(CLOCK_MONOTONIC);
  if (stall) {
    usleep(stall * 1000);
    if (qk) sample_q(t, t0); // depth at the moment we finally look
  }
  while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
    for (int i = 0; i < vlen; i++) {
      mm[i].msg_hdr.msg_control = cms[i]; mm[i].msg_hdr.msg_controllen = sizeof cms[i];
    }
    int n;
    if (wmode != 'r' && !ready) {
      struct epoll_event ev;
      switch (wmode) {
      case 'p': { struct pollfd pf = {t->fd, POLLIN, 0}; poll(&pf, 1, 100); break; }
      case 's': { fd_set fs; FD_ZERO(&fs); FD_SET(t->fd, &fs); struct timeval tv = {0, 100000}; select(t->fd + 1, &fs, 0, 0, &tv); break; }
      case 'z': epoll_wait(ep, &ev, 1, 0); break;
      default: epoll_wait(ep, &ev, 1, 100); break;
      }
      ready = (wmode == 'd' || wmode == 'E');
    }
    int nb = poll_ || wmode != 'r';
    if (vlen == 1) {
      ssize_t r = recvmsg(t->fd, &mm[0].msg_hdr, nb ? MSG_DONTWAIT : 0);
      n = r < 0 ? -1 : 1; if (r >= 0) mm[0].msg_len = r;
    } else n = recvmmsg(t->fd, mm, vlen, nb ? MSG_DONTWAIT : MSG_WAITFORONE, NULL);
    if (n < 0) {
      if (errno == EAGAIN || errno == EINTR) { ready = 0; continue; }
      DIE("recv");
    }
    uint64_t rt = wait_ts ? now(CLOCK_REALTIME) : 0;
    t->calls++;
    for (int i = 0; i < n; i++) handle(t, &mm[i].msg_hdr, bufs[i], mm[i].msg_len, rt);
    atomic_fetch_add_explicit(&t->dg, n, memory_order_relaxed);
    if (qk && t->calls % qk == 0) sample_q(t, t0);
  }
  FILE *f = fopen("/proc/thread-self/schedstat", "r");
  if (f) { if (fscanf(f, "%llu %llu %llu", &t->ss[0], &t->ss[1], &t->ss[2]) != 3) t->ss[1] = 0; fclose(f); }
  return NULL;
}

static int mksock(int idx) {
  addr_t a; socklen_t al = mkaddr(&a, uds, idx);
  int fd = socket(uds ? AF_UNIX : AF_INET, SOCK_DGRAM, 0), one = 1;
  if (fd < 0) DIE("socket");
  if (uds) unlink(a.un.sun_path);
  else if (nsock > 1 && setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one)) DIE("SO_REUSEPORT");
  if (rcvbuf && setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf)) DIE("SO_RCVBUF");
  if (wait_ts && setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof one)) DIE("SO_TIMESTAMPNS");
  struct timeval tv = {0, 100000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  if (bind(fd, &a.sa, al)) DIE("bind");
  return fd;
}

int main(int argc, char **argv) {
  if (getenv("TRACE_STALL_US")) { tm_thresh = atol(getenv("TRACE_STALL_US")) * 1000;
    tm_fd = open("/sys/kernel/tracing/trace_marker", O_WRONLY); ton_fd = open("/sys/kernel/tracing/tracing_on", O_WRONLY); }
  for (int o; (o = getopt(argc, argv, "umR:T:BM:s:S:wq:o:C:i:PQ:W:I:H:E:")) != -1;) switch (o) {
    case 'u': uds = 1; break;            case 'm': count = 1; break;
    case 'R': nsock = atoi(optarg); break; case 'T': nthr = atoi(optarg); break;
    case 'B': cbpf = 1; break;           case 'M': vlen = atoi(optarg); break;
    case 's': rcvbuf = atoi(optarg); break; case 'S': stall = atoi(optarg); break;
    case 'w': wait_ts = 1; break;        case 'q': qk = atoi(optarg); break;
    case 'o': qout = optarg; break;      case 'C': cpu0 = atoi(optarg); break;
    case 'Q': seqout = optarg; break;
    case 'i': idle = atoi(optarg); break; case 'P': poll_ = 1; break;
    case 'W': wmode = optarg[0]; break;
    case 'I': { char *c = strchr(optarg, ':'); if (!c) { fprintf(stderr, "-I name:arg\n"); return 2; } *c = 0; ing_arg = c + 1; if (!(ing = ingest_find(optarg))) { fprintf(stderr, "unknown ingest %s\n", optarg); return 2; } break; }
    case 'H': spin_us = atoll(optarg); break;
    case 'E': exit_metrics = strtoull(optarg, 0, 0); break;
    default: return 2;
  }
  if (vlen < 1 || vlen > MAXV) vlen = MAXV;
  signal(SIGINT, tsig); signal(SIGTERM, tsig);
  int fds[64], nt = nsock * nthr;
  if (ing) {
    if (nsock != 1 || nthr != 1) { fprintf(stderr, "-I supports one thread, one source\n"); return 2; }
    ingest_cfg cfg = {ing_arg, rcvbuf ? (uint64_t)rcvbuf : 1u << 24, wmode == 'r' || wmode == 'z' || wmode == 'h' ? wmode : 'r', spin_us * 1000};
    if (!(ing_ctx = ing->open(&cfg))) DIE("ingest open");
  } else for (int i = 0; i < nsock; i++) fds[i] = mksock(i);
  if (cbpf && !uds && !ing) {
    struct sock_filter f[] = {
      {BPF_LD | BPF_W | BPF_ABS, 0, 0, SKF_AD_OFF + SKF_AD_CPU},
      {BPF_ALU | BPF_MOD | BPF_K, 0, 0, (uint32_t)nsock},
      {BPF_RET | BPF_A, 0, 0, 0}};
    struct sock_fprog p = {3, f};
    if (setsockopt(fds[0], SOL_SOCKET, SO_ATTACH_REUSEPORT_CBPF, &p, sizeof p)) DIE("CBPF");
  }
  thr_t *T = calloc(nt, sizeof *T);
  for (int i = 0; i < nt; i++) {
    T[i].sock = i % nsock; T[i].fd = fds[T[i].sock]; T[i].cpu = cpu0 < 0 ? -1 : cpu0 + i;
    if (qout && i == 0) T[i].qs = malloc((T[i].qcap = 1 << 24) * 8);
    pthread_create(&T[i].t, NULL, run, &T[i]);
  }
  fprintf(stderr, "ready\n");
  // Exit once traffic has started and then gone quiet for `idle` ms.
  uint64_t last = 0, quiet = 0, first = 0, lastrx = 0;
  while (!atomic_load(&stop)) {
    usleep(10000);
    uint64_t s = 0;
    for (int i = 0; i < nt; i++) s += atomic_load_explicit(&T[i].dg, memory_order_relaxed);
    uint64_t tn = now(CLOCK_MONOTONIC);
    if (exit_metrics) { uint64_t m = 0; for (int i = 0; i < nt; i++) m += atomic_load_explicit((_Atomic uint64_t *)&T[i].metrics, memory_order_relaxed); if (m >= exit_metrics) break; }
    if (s && !first) first = tn;
    if (s != last) { last = s; quiet = 0; lastrx = tn; }
    else if (s && (quiet += 10) >= (uint64_t)idle) break;
  }
  atomic_store(&stop, 1);
  for (int i = 0; i < nt; i++) pthread_join(T[i].t, NULL);

  uint64_t dg = 0, by = 0, me = 0, ca = 0, qm = 0;
  uint64_t dropsock[64] = {0}, dgsock[64] = {0};
  hist_t *w = calloc(1, sizeof *w);
  for (int i = 0; i < nt; i++) {
    dg += T[i].dg; by += T[i].bytes; me += T[i].metrics; ca += T[i].calls;
    if (T[i].qmax > qm) qm = T[i].qmax;
    dgsock[T[i].sock] += T[i].dg;
    hmerge(w, &T[i].wait);
  }
  uint64_t drops = 0;
  if (!ing) for (int i = 0; i < nsock; i++) drops += dropsock[i] = meminfo(fds[i], SK_MEMINFO_DROPS);
  double secs = first && lastrx > first ? (lastrx - first) / 1e9 : 0;
  printf("srv dgrams=%lu bytes=%lu metrics=%lu calls=%lu drops=%lu secs=%.3f dgram_per_s=%.0f",
         dg, by, me, ca, drops, secs, secs ? dg / secs : 0);
  if (count) printf(" metric_per_s=%.0f", secs ? me / secs : 0);
  if (qk) printf(" rmem_peak=%lu rmem_mean=%.0f", qm, T[0].qn ? (double)T[0].qsum / T[0].qn : 0);
  if (wait_ts) printf(" wait_p50_us=%.1f wait_p99_us=%.1f wait_max_us=%.1f",
                      hpct(w, .5) / 1e3, hpct(w, .99) / 1e3, w->max / 1e3);
  if (ing) ing->stats(ing_ctx, stdout);
  else { int eff = 0; socklen_t el = sizeof eff; getsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &eff, &el); printf(" rcvbuf_eff=%d", eff); }
  printf(" t0_oncpu_ms=%.1f t0_runq_wait_ms=%.2f t0_slices=%llu", T[0].ss[0] / 1e6, T[0].ss[1] / 1e6, T[0].ss[2]);
  if (nsock > 1) { printf(" per_sock="); for (int i = 0; i < nsock; i++) printf("%s%lu", i ? "," : "", dgsock[i]); }
  printf("\n");
  if (qout && T[0].qs) {
    FILE *f = fopen(qout, "w");
    for (size_t i = 0; i < T[0].qlen; i += 5)
      fprintf(f, "%lu %lu %lu %lu %lu\n", T[0].qs[i], T[0].qs[i + 1], T[0].qs[i + 2], T[0].qs[i + 3], T[0].qs[i + 4]);
    fclose(f);
  }
  if (seqout) {
    FILE *f = fopen(seqout, "w"); uint64_t rx = 0, lost = 0, runs = 0, ro = 0;
    for (int i = 0; i < nt; i++) {
      for (int j = 0; j < MAXSTREAM; j++) { rx += T[i].st[j].rx; lost += T[i].st[j].lost; runs += T[i].st[j].runs; ro += T[i].st[j].reorder; }
      for (size_t j = 0; j < T[i].nev; j++) { lossev_t *e = &T[i].ev[j];
        fprintf(f, "%lu %lu %lu %lu %lu %lu %lu\n", e->thr, e->first, e->n, e->prt, e->nrt, e->pst, e->nst); }
    }
    fclose(f);
    char fn[512]; snprintf(fn, sizeof fn, "%s.stalls", seqout); f = fopen(fn, "w"); // t_end recv_gap send_gap latency d_wall d_oncpu d_runq
    for (int i = 0; i < nt; i++) for (size_t j = 0; j < T[i].nstall; j += 8) fprintf(f, "%lu %lu %lu %lu %lu %lu %lu\n", T[i].stall[j], T[i].stall[j + 1], T[i].stall[j + 2], T[i].stall[j + 3], T[i].stall[j + 4], T[i].stall[j + 5], T[i].stall[j + 6]);
    fclose(f);
    hist_t *lh = calloc(1, sizeof *lh); for (int i = 0; i < nt; i++) hmerge(lh, &T[i].lat);
    printf("seq rx=%lu lost_inferred=%lu loss_runs=%lu reordered=%lu lat_p50_us=%.1f lat_p99_us=%.1f lat_max_us=%.1f\n", rx, lost, runs, ro,
           hpct(lh, .5) / 1e3, hpct(lh, .99) / 1e3, lh->max / 1e3);
  }
  if (ing) ing->close(ing_ctx);
  if (uds) for (int i = 0; i < nsock; i++) { addr_t a; mkaddr(&a, 1, i); unlink(a.un.sun_path); }
  return 0;
}
