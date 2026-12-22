// Host test for the engine of Chromium's LikeOS audio backend
// (ports/xorg/chromium/.../media/audio/likeos/likeos_audio_core.c).
//
// The engine and the real libaudio run natively, and every connection goes
// over a socketpair to a fake audiod in a thread of its own.  The fake
// speaks the real protocol: credit flow control, a device that takes a
// period of every playing stream every 5 ms and reports underruns, latency
// with timestamps, pause/resume/flush, and a capture device that sends
// numbered frames.  It can go away (a restart: every connection dropped,
// new ones refused), come back, stop consuming (a hang) and drop capture
// data.  The engine threads run as Chromium runs them: step() in a loop,
// stopped through the wake-up pipe.
//
// Scenarios: delay model arithmetic; playback with delay accuracy against
// the fake's own play-out log; underrun reported as a glitch; stop/start;
// service restart (silent rendering on the clock, reconnect, backoff 1 s
// then 2 s); service absent at open; refused stream; hung service; many
// streams at once; capture with capture times and continuity; capture
// with dropped data; capture across a service restart (silence filled in,
// times forward only); no capture device.
//
// Copyright (C) 2026 The LikeOS Project

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <audio/audio.h>
#include <audio/protocol.h>

#include "la_internal.h"
#include "media/audio/likeos/likeos_audio_core.h"

static int g_failures;
static int g_checks;

#define CHECK(cond)                                                     \
  do {                                                                  \
    g_checks++;                                                         \
    if (!(cond)) {                                                      \
      g_failures++;                                                     \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
    }                                                                   \
  } while (0)

#define CHECK_MSG(cond, ...)                                            \
  do {                                                                  \
    g_checks++;                                                         \
    if (!(cond)) {                                                      \
      g_failures++;                                                     \
      fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);   \
      fprintf(stderr, __VA_ARGS__);                                     \
      fprintf(stderr, "\n");                                            \
    }                                                                   \
  } while (0)

#define MS 1000000ull

static uint64_t now_ns(void) {
  return lkac_now_ns();
}

static void sleep_ms(unsigned ms) {
  struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
  while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
  }
}

/* ===========================================================================
 * The fake audiod
 * ======================================================================== */

#define MAX_CONNS 64
#define PERIOD_NS (5 * MS)
#define LOG_MAX 8192
#define CAP_CHUNK_NS (10 * MS)

struct playlog {
  uint64_t pos; /* first stream frame taken in this period */
  uint64_t t;   /* the period's time */
};

struct fconn {
  int fd;
  int kind;
  int dead;
  uint8_t rx[AUDIOD_MAX_PAYLOAD + sizeof(struct aud_header)];
  size_t rx_len;

  /* playback */
  int has_stream;
  uint32_t rate, channels, fb;
  uint64_t buffer_bytes, request_min, prebuf_bytes;
  uint64_t fill;       /* bytes buffered */
  uint64_t credit_out; /* bytes the client may still send */
  int paused, prebuffering;
  uint32_t underruns;
  uint64_t received_frames, played_frames;
  struct playlog* log;
  int nlog;

  /* capture */
  int cap_open, cap_running;
  uint32_t cap_rate, cap_channels;
  uint64_t cap_pos, cap_next_ns, cap_start_ns, cap_start_pos;
  uint32_t cap_overruns;
};

struct fake {
  pthread_t th;
  pthread_mutex_t mu;
  int wake[2];
  int stop;
  int up;           /* accepting connections */
  int drop_all;     /* command: drop every connection */
  int hang;         /* the device takes nothing */
  int refuse_open;  /* STREAM_OPEN answered with ERROR EBUSY */
  int no_capture;   /* CAPTURE_START answered with ERROR ENODEV */
  int drop_capture; /* command: drop the next capture chunks */
  uint64_t dev_delay_ns;
  uint64_t next_period_ns;
  struct fconn* c[MAX_CONNS];
  int nc;
  uint32_t next_id;

  /* results */
  int violations;
  uint64_t conns_total;
  uint64_t attempt_ns[64]; /* connection attempts (playback and capture) */
  int attempts;
  /* the last finished playback stream, kept for the accuracy check */
  struct playlog* kept_log;
  int kept_nlog;
  uint32_t kept_rate;
  uint64_t kept_received;
  uint32_t kept_underruns;
};

static struct fake g_fake;

static void fk_violation(const char* what) {
  g_fake.violations++;
  fprintf(stderr, "  fake audiod: violation: %s\n", what);
}

static void fk_send(struct fconn* c, uint32_t type, const void* p,
                    uint32_t len) {
  struct aud_header h = {type, len};
  struct iovec v[2] = {{&h, sizeof(h)}, {(void*)p, len}};
  struct msghdr m;
  size_t total = sizeof(h) + len, done = 0;

  if (c->dead)
    return;
  while (done < total) {
    struct iovec vv[2];
    int n = 0;
    size_t skip = done;
    ssize_t k;

    for (int i = 0; i < 2; i++) {
      if (v[i].iov_len <= skip) {
        skip -= v[i].iov_len;
        continue;
      }
      vv[n].iov_base = (uint8_t*)v[i].iov_base + skip;
      vv[n].iov_len = v[i].iov_len - skip;
      skip = 0;
      n++;
    }
    memset(&m, 0, sizeof(m));
    m.msg_iov = vv;
    m.msg_iovlen = (size_t)n;
    k = sendmsg(c->fd, &m, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (k < 0 && errno == EINTR)
      continue;
    if (k < 0 && errno == EAGAIN) {
      struct pollfd pf = {c->fd, POLLOUT, 0};
      if (poll(&pf, 1, 5000) <= 0) {
        fk_violation("client stopped reading");
        c->dead = 1;
        return;
      }
      continue;
    }
    if (k <= 0) {
      c->dead = 1;
      return;
    }
    done += (size_t)k;
  }
}

static void fk_ok(struct fconn* c) {
  fk_send(c, AUD_MSG_OK, NULL, 0);
}

static void fk_error(struct fconn* c, int code, const char* msg) {
  struct aud_error e;

  memset(&e, 0, sizeof(e));
  e.code = code;
  snprintf(e.message, sizeof(e.message), "%s", msg);
  fk_send(c, AUD_MSG_ERROR, &e, sizeof(e));
}

static void fk_grant(struct fconn* c, int force) {
  uint64_t room = c->buffer_bytes - c->fill;
  uint64_t grant;
  struct aud_request rq;

  if (room <= c->credit_out)
    return;
  grant = room - c->credit_out;
  grant -= grant % c->fb;
  if (grant == 0 || (!force && grant < c->request_min))
    return;
  memset(&rq, 0, sizeof(rq));
  rq.bytes = (uint32_t)grant;
  c->credit_out += grant;
  fk_send(c, AUD_MSG_REQUEST, &rq, sizeof(rq));
}

static uint64_t fk_frames_ns(uint64_t frames, uint32_t rate) {
  return frames * 1000000000ull / rate;
}

static void fk_stream_open(struct fconn* c, const uint8_t* p, uint32_t len) {
  struct aud_stream_open o;
  struct aud_stream_opened rep;
  uint32_t ms;

  if (len != sizeof(o) || c->has_stream) {
    fk_violation("bad STREAM_OPEN");
    c->dead = 1;
    return;
  }
  memcpy(&o, p, sizeof(o));
  if (g_fake.refuse_open) {
    fk_error(c, -EBUSY, "too many streams for this user");
    return;
  }
  if (o.format != AUD_FMT_F32_LE || o.rate < 4000 || o.channels < 1 ||
      o.channels > 8 || !(o.flags & AUD_STREAM_START_PAUSED) ||
      o.role != AUD_ROLE_WEB) {
    fk_violation("unexpected stream format/flags/role");
  }
  ms = o.buffer_ms ? o.buffer_ms : 40;
  c->has_stream = 1;
  c->rate = o.rate;
  c->channels = o.channels;
  c->fb = 4 * o.channels;
  c->buffer_bytes = (uint64_t)o.rate * ms / 1000 * c->fb;
  c->request_min = c->buffer_bytes / 4 - (c->buffer_bytes / 4) % c->fb;
  c->prebuf_bytes = (uint64_t)o.rate * 30 / 1000 * c->fb;
  if (c->prebuf_bytes > c->buffer_bytes / 2)
    c->prebuf_bytes = c->buffer_bytes / 2 - (c->buffer_bytes / 2) % c->fb;
  c->credit_out = c->buffer_bytes;
  c->paused = (o.flags & AUD_STREAM_START_PAUSED) ? 1 : 0;
  c->prebuffering = 1;
  c->log = calloc(LOG_MAX, sizeof(*c->log));
  memset(&rep, 0, sizeof(rep));
  rep.stream_id = ++g_fake.next_id;
  rep.buffer_bytes = (uint32_t)c->buffer_bytes;
  rep.request_bytes = (uint32_t)c->buffer_bytes;
  fk_send(c, AUD_MSG_STREAM_OPEN, &rep, sizeof(rep));
}

static void fk_latency(struct fconn* c) {
  struct aud_latency l;
  uint64_t now = now_ns();
  uint64_t to_next =
      g_fake.next_period_ns > now ? g_fake.next_period_ns - now : 0;

  memset(&l, 0, sizeof(l));
  /* A frame written now is taken after what is buffered, at the next
   * period, and heard dev_delay after that. */
  l.latency_us =
      (to_next + fk_frames_ns(c->fill / c->fb, c->rate) + g_fake.dev_delay_ns) /
      1000;
  l.played_frames = c->played_frames;
  l.timestamp_ns = now;
  l.underruns = c->underruns;
  fk_send(c, AUD_MSG_GET_LATENCY, &l, sizeof(l));
}

static void fk_capture_open(struct fconn* c, const uint8_t* p, uint32_t len) {
  struct aud_capture_open o;
  struct aud_capture_opened rep;

  if (len != sizeof(o) || c->cap_open) {
    fk_violation("bad CAPTURE_OPEN");
    c->dead = 1;
    return;
  }
  memcpy(&o, p, sizeof(o));
  if (o.format != AUD_FMT_F32_LE || o.flags != 0)
    fk_violation("unexpected capture format/flags");
  c->cap_open = 1;
  c->cap_rate = o.rate;
  c->cap_channels = o.channels;
  memset(&rep, 0, sizeof(rep));
  rep.stream_id = ++g_fake.next_id;
  rep.period_frames = o.rate / 100;
  rep.buffer_bytes = o.rate / 5 * o.channels * 4;
  fk_send(c, AUD_MSG_CAPTURE_OPEN, &rep, sizeof(rep));
}

/* One frame of the capture signal: channel 0 counts frames modulo 4096,
 * channel 1 counts the 4096-blocks, both scaled to [0, 1). */
static float cap_sample(uint64_t pos, uint32_t ch) {
  if (ch == 0)
    return (float)(pos % 4096) / 4096.0f;
  if (ch == 1)
    return (float)((pos / 4096) % 4096) / 4096.0f;
  return 0.25f;
}

static uint64_t cap_pos_of(const float* frame, uint32_t channels) {
  uint64_t lo = (uint64_t)lrintf(frame[0] * 4096.0f);
  uint64_t hi = channels > 1 ? (uint64_t)lrintf(frame[1] * 4096.0f) : 0;
  return hi * 4096 + lo;
}

static void fk_capture_tick(struct fconn* c, uint64_t now) {
  static uint8_t buf[AUDIOD_MAX_PAYLOAD];

  while (c->cap_running && !c->dead && now >= c->cap_next_ns) {
    uint32_t frames = c->cap_rate / 100;
    uint32_t fb = c->cap_channels * 4;
    struct aud_capture_data h;
    float* s;

    if (g_fake.drop_capture > 0) {
      /* The service dropped this chunk (a reader too slow): the position
       * jumps, the overrun count goes up. */
      g_fake.drop_capture--;
      c->cap_pos += frames;
      c->cap_overruns++;
      c->cap_next_ns += CAP_CHUNK_NS;
      continue;
    }
    memset(&h, 0, sizeof(h));
    h.position = c->cap_pos;
    h.timestamp_ns = c->cap_start_ns +
                     fk_frames_ns(c->cap_pos - c->cap_start_pos, c->cap_rate);
    h.frames = frames;
    h.overruns = c->cap_overruns;
    memcpy(buf, &h, sizeof(h));
    s = (float*)(buf + sizeof(h));
    for (uint32_t i = 0; i < frames; i++)
      for (uint32_t ch = 0; ch < c->cap_channels; ch++)
        s[i * c->cap_channels + ch] = cap_sample(c->cap_pos + i, ch);
    fk_send(c, AUD_MSG_CAPTURE_DATA, buf, (uint32_t)(sizeof(h) + frames * fb));
    c->cap_pos += frames;
    c->cap_next_ns += CAP_CHUNK_NS;
  }
}

static void fk_period(uint64_t t);

/* Take the periods that are due before anything else happens, so that the
 * fake's answers match its device even when its thread runs late. */
static void fk_catch_up(uint64_t now) {
  while (now >= g_fake.next_period_ns) {
    if (!g_fake.hang)
      fk_period(g_fake.next_period_ns);
    g_fake.next_period_ns += PERIOD_NS;
  }
}

static void fk_message(struct fconn* c, uint32_t type, const uint8_t* p,
                       uint32_t len) {
  fk_catch_up(now_ns());
  if (c->kind == 0) {
    struct aud_hello h;
    struct aud_hello_reply rep;

    if (type != AUD_MSG_HELLO || len != sizeof(h)) {
      fk_violation("no HELLO first");
      c->dead = 1;
      return;
    }
    memcpy(&h, p, sizeof(h));
    c->kind = (int)h.kind;
    memset(&rep, 0, sizeof(rep));
    rep.version = AUDIOD_PROTOCOL_VERSION;
    rep.client_id = ++g_fake.next_id;
    rep.rate = 48000;
    rep.channels = 2;
    rep.format = AUD_FMT_S16_LE;
    fk_send(c, AUD_MSG_HELLO, &rep, sizeof(rep));
    return;
  }
  if (c->kind == AUD_CLIENT_CAPTURE) {
    switch (type) {
      case AUD_MSG_CAPTURE_OPEN:
        fk_capture_open(c, p, len);
        return;
      case AUD_MSG_CAPTURE_START:
        if (g_fake.no_capture) {
          fk_error(c, -ENODEV, "no capture device");
          return;
        }
        if (!c->cap_running) {
          c->cap_running = 1;
          c->cap_start_ns = now_ns();
          c->cap_start_pos = c->cap_pos;
          c->cap_next_ns = c->cap_start_ns + CAP_CHUNK_NS;
        }
        fk_ok(c);
        return;
      case AUD_MSG_CAPTURE_STOP:
        c->cap_running = 0;
        fk_ok(c);
        return;
      default:
        fk_violation("unexpected message on a capture connection");
        c->dead = 1;
        return;
    }
  }
  if (c->kind != AUD_CLIENT_STREAM) {
    fk_violation("unexpected connection kind");
    c->dead = 1;
    return;
  }
  if (type == AUD_MSG_STREAM_OPEN) {
    fk_stream_open(c, p, len);
    return;
  }
  if (!c->has_stream) {
    fk_violation("stream message before STREAM_OPEN");
    c->dead = 1;
    return;
  }
  switch (type) {
    case AUD_MSG_DATA:
      if (len % c->fb) {
        fk_violation("DATA not whole frames");
        c->dead = 1;
        return;
      }
      if (len > c->credit_out) {
        fk_violation("DATA beyond credit");
        c->dead = 1;
        return;
      }
      c->credit_out -= len;
      c->fill += len;
      c->received_frames += len / c->fb;
      if (c->prebuffering && c->fill >= c->prebuf_bytes)
        c->prebuffering = 0;
      return;
    case AUD_MSG_FLUSH:
      c->fill = 0;
      c->prebuffering = 1;
      fk_ok(c);
      fk_grant(c, 1);
      return;
    case AUD_MSG_PAUSE:
      c->paused = 1;
      fk_ok(c);
      return;
    case AUD_MSG_RESUME:
      c->paused = 0;
      fk_ok(c);
      return;
    case AUD_MSG_GET_LATENCY:
      fk_latency(c);
      return;
    case AUD_MSG_SET_STREAM_VOLUME:
    case AUD_MSG_SET_STREAM_MUTE:
      fk_ok(c);
      return;
    case AUD_MSG_STREAM_CLOSE:
      /* goodbye from la_close(); the connection ends next */
      c->paused = 1;
      return;
    default:
      fprintf(stderr, "  fake audiod: message type %u\n", type);
      fk_violation("unexpected stream message");
      c->dead = 1;
      return;
  }
}

static void fk_read(struct fconn* c) {
  for (;;) {
    ssize_t k = recv(c->fd, c->rx + c->rx_len, sizeof(c->rx) - c->rx_len,
                     MSG_DONTWAIT);
    if (k < 0 && errno == EINTR)
      continue;
    if (k < 0 && errno == EAGAIN)
      break;
    if (k <= 0) {
      c->dead = 1;
      return;
    }
    c->rx_len += (size_t)k;
    for (;;) {
      struct aud_header h;

      if (c->rx_len < sizeof(h))
        break;
      memcpy(&h, c->rx, sizeof(h));
      if (h.len > AUDIOD_MAX_PAYLOAD) {
        fk_violation("message too long");
        c->dead = 1;
        return;
      }
      if (c->rx_len < sizeof(h) + h.len)
        break;
      fk_message(c, h.type, c->rx + sizeof(h), h.len);
      if (c->dead)
        return;
      memmove(c->rx, c->rx + sizeof(h) + h.len,
              c->rx_len - sizeof(h) - h.len);
      c->rx_len -= sizeof(h) + h.len;
    }
  }
}

/* The device: every period, each playing stream gives up one period. */
static void fk_period(uint64_t t) {
  for (int i = 0; i < g_fake.nc; i++) {
    struct fconn* c = g_fake.c[i];
    uint64_t want, take;

    if (c->dead || !c->has_stream || c->paused || c->prebuffering)
      continue;
    want = (uint64_t)c->rate * (PERIOD_NS / MS) / 1000 * c->fb;
    take = c->fill < want ? c->fill : want;
    if (c->nlog < LOG_MAX && take) {
      c->log[c->nlog].pos = c->played_frames;
      c->log[c->nlog].t = t;
      c->nlog++;
    }
    c->fill -= take;
    c->played_frames += take / c->fb;
    if (take < want) {
      /* ran dry: wait for a refill before playing again */
      c->underruns++;
      c->prebuffering = 1;
    }
    fk_grant(c, 0);
  }
}

static void fk_free(struct fconn* c) {
  if (c->has_stream && c->nlog > 0) {
    free(g_fake.kept_log);
    g_fake.kept_log = c->log;
    g_fake.kept_nlog = c->nlog;
    g_fake.kept_rate = c->rate;
    g_fake.kept_received = c->received_frames;
    g_fake.kept_underruns = c->underruns;
    c->log = NULL;
  }
  free(c->log);
  close(c->fd);
  free(c);
}

static void* fk_thread(void* arg) {
  (void)arg;
  pthread_mutex_lock(&g_fake.mu);
  g_fake.next_period_ns = now_ns() + PERIOD_NS;
  while (!g_fake.stop) {
    struct pollfd pf[MAX_CONNS + 1];
    uint64_t now = now_ns();
    int n = 0, timeout;

    if (g_fake.drop_all) {
      g_fake.drop_all = 0;
      for (int i = 0; i < g_fake.nc; i++)
        g_fake.c[i]->dead = 1;
    }
    /* reap */
    for (int i = 0; i < g_fake.nc;) {
      if (g_fake.c[i]->dead) {
        fk_free(g_fake.c[i]);
        g_fake.c[i] = g_fake.c[--g_fake.nc];
      } else {
        i++;
      }
    }
    fk_catch_up(now);
    for (int i = 0; i < g_fake.nc; i++)
      fk_capture_tick(g_fake.c[i], now);

    pf[n].fd = g_fake.wake[0];
    pf[n].events = POLLIN;
    pf[n].revents = 0;
    n++;
    for (int i = 0; i < g_fake.nc; i++) {
      pf[n].fd = g_fake.c[i]->fd;
      pf[n].events = POLLIN;
      pf[n].revents = 0;
      n++;
    }
    timeout = (int)((g_fake.next_period_ns - now) / MS) + 1;
    pthread_mutex_unlock(&g_fake.mu);
    poll(pf, (nfds_t)n, timeout);
    pthread_mutex_lock(&g_fake.mu);
    if (pf[0].revents & POLLIN) {
      char b[64];
      while (read(g_fake.wake[0], b, sizeof(b)) > 0) {
      }
    }
    for (int i = 1; i < n; i++) {
      if (!(pf[i].revents & (POLLIN | POLLHUP | POLLERR)))
        continue;
      /* the table may have grown, never shrunk, since the poll */
      for (int j = 0; j < g_fake.nc; j++) {
        if (g_fake.c[j]->fd == pf[i].fd && !g_fake.c[j]->dead) {
          fk_read(g_fake.c[j]);
          break;
        }
      }
    }
  }
  for (int i = 0; i < g_fake.nc; i++)
    fk_free(g_fake.c[i]);
  g_fake.nc = 0;
  pthread_mutex_unlock(&g_fake.mu);
  return NULL;
}

static void fk_poke(void) {
  char b = 1;
  if (write(g_fake.wake[1], &b, 1) < 0) {
  }
}

static void fk_start(void) {
  memset(&g_fake, 0, sizeof(g_fake));
  pthread_mutex_init(&g_fake.mu, NULL);
  if (pipe2(g_fake.wake, O_NONBLOCK | O_CLOEXEC) < 0)
    abort();
  g_fake.up = 1;
  g_fake.dev_delay_ns = 20 * MS;
  pthread_create(&g_fake.th, NULL, fk_thread, NULL);
}

static void fk_stop(void) {
  pthread_mutex_lock(&g_fake.mu);
  g_fake.stop = 1;
  pthread_mutex_unlock(&g_fake.mu);
  fk_poke();
  pthread_join(g_fake.th, NULL);
  close(g_fake.wake[0]);
  close(g_fake.wake[1]);
  free(g_fake.kept_log);
  pthread_mutex_destroy(&g_fake.mu);
}

/* The service goes away (every connection dropped, new ones refused). */
static void fk_down(void) {
  pthread_mutex_lock(&g_fake.mu);
  g_fake.up = 0;
  g_fake.drop_all = 1;
  pthread_mutex_unlock(&g_fake.mu);
  fk_poke();
}

static void fk_up(void) {
  pthread_mutex_lock(&g_fake.mu);
  g_fake.up = 1;
  pthread_mutex_unlock(&g_fake.mu);
}

static void fk_set(int* field, int v) {
  pthread_mutex_lock(&g_fake.mu);
  *field = v;
  pthread_mutex_unlock(&g_fake.mu);
  fk_poke();
}

static int fk_get(const int* field) {
  int v;
  pthread_mutex_lock(&g_fake.mu);
  v = *field;
  pthread_mutex_unlock(&g_fake.mu);
  return v;
}

/* A new connection: the client end, or -errno when the service is down. */
static int fk_connect(void) {
  int sv[2];
  struct fconn* c;

  pthread_mutex_lock(&g_fake.mu);
  if (g_fake.attempts < 64)
    g_fake.attempt_ns[g_fake.attempts] = now_ns();
  g_fake.attempts++;
  if (!g_fake.up || g_fake.nc >= MAX_CONNS) {
    pthread_mutex_unlock(&g_fake.mu);
    return -ECONNREFUSED;
  }
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
    pthread_mutex_unlock(&g_fake.mu);
    return -errno;
  }
  c = calloc(1, sizeof(*c));
  c->fd = sv[0];
  g_fake.c[g_fake.nc++] = c;
  g_fake.conns_total++;
  pthread_mutex_unlock(&g_fake.mu);
  fk_poke();
  return sv[1];
}

static la_stream* ops_open_stream(void* ctx, const la_format* fmt,
                                  const la_stream_options* opt, int* err) {
  int fd = fk_connect();
  (void)ctx;
  if (fd < 0) {
    *err = fd;
    return NULL;
  }
  return lai_stream_open_fd(fd, fmt, opt, err);
}

static la_capture* ops_open_capture(void* ctx, const la_format* fmt,
                                    const la_capture_options* opt, int* err) {
  int fd = fk_connect();
  (void)ctx;
  if (fd < 0) {
    *err = fd;
    return NULL;
  }
  return lai_capture_open_fd(fd, fmt, opt, err);
}

static int g_verbose;

static void ops_log(void* ctx, const char* msg) {
  (void)ctx;
  if (g_verbose)
    fprintf(stderr, "  engine: %s\n", msg);
}

static const struct lkac_ops g_ops = {ops_open_stream, ops_open_capture,
                                      ops_log, NULL};

/* ===========================================================================
 * Playback driver: an engine on its own thread, as in Chromium
 * ======================================================================== */

#define REC_MAX 4096

struct out_rec {
  uint64_t first_frame; /* rendered frame index of the quantum's first frame */
  uint64_t heard_ns;    /* when the engine said it would be heard */
  int degraded;
};

struct outdrv {
  struct lkac_out o;
  pthread_t th;
  int wake_rd, wake_wr;
  volatile int stop;
  pthread_mutex_t mu;
  uint64_t calls;
  uint64_t frames;
  uint64_t glitches;
  uint64_t glitch_ns;
  int64_t min_delay, max_delay;
  int stall_at_call; /* the renderer blocks once, at this call (0 = never) */
  unsigned stall_ms;
  struct out_rec* rec;
  int nrec;
};

static uint32_t drv_render(void* ctx, float* data, uint32_t frames,
                           int64_t delay_ns, uint64_t delay_ts_ns,
                           uint32_t glitches, uint64_t glitch_ns) {
  struct outdrv* d = ctx;

  pthread_mutex_lock(&d->mu);
  if (d->rec && d->nrec < REC_MAX) {
    d->rec[d->nrec].first_frame = d->frames;
    d->rec[d->nrec].heard_ns = delay_ts_ns + (uint64_t)delay_ns;
    d->rec[d->nrec].degraded = d->o.degraded;
    d->nrec++;
  }
  d->calls++;
  d->frames += frames;
  d->glitches += glitches;
  d->glitch_ns += glitch_ns;
  if (d->calls == 1 || delay_ns < d->min_delay)
    d->min_delay = delay_ns;
  if (d->calls == 1 || delay_ns > d->max_delay)
    d->max_delay = delay_ns;
  pthread_mutex_unlock(&d->mu);
  for (uint32_t i = 0; i < frames * d->o.cfg.channels; i++)
    data[i] = 0.5f * sinf((float)i * 0.01f);
  if (d->stall_at_call && d->calls == (uint64_t)d->stall_at_call)
    sleep_ms(d->stall_ms);
  return frames;
}

static void* drv_thread(void* arg) {
  struct outdrv* d = arg;
  while (!d->stop)
    lkac_out_step(&d->o, d->wake_rd, 100);
  return NULL;
}

static int drv_init(struct outdrv* d, uint32_t rate, uint32_t channels) {
  struct lkac_out_params p = {rate, channels, rate / 100, 40, AUD_ROLE_WEB};
  int r;

  memset(d, 0, sizeof(*d));
  pthread_mutex_init(&d->mu, NULL);
  r = lkac_out_init(&d->o, &p, "harness", "test stream", &g_ops, drv_render,
                    d);
  if (r < 0)
    return r;
  return lkac_wake_open(&d->wake_rd, &d->wake_wr);
}

static void drv_start(struct outdrv* d) {
  lkac_out_start(&d->o);
  d->stop = 0;
  pthread_create(&d->th, NULL, drv_thread, d);
}

static void drv_stop(struct outdrv* d) {
  d->stop = 1;
  lkac_wake(d->wake_wr);
  pthread_join(d->th, NULL);
  lkac_out_stop(&d->o);
}

static void drv_free(struct outdrv* d) {
  lkac_out_destroy(&d->o);
  lkac_wake_close(d->wake_rd, d->wake_wr);
  free(d->rec);
  pthread_mutex_destroy(&d->mu);
}

static uint64_t drv_frames(struct outdrv* d) {
  uint64_t f;
  pthread_mutex_lock(&d->mu);
  f = d->frames;
  pthread_mutex_unlock(&d->mu);
  return f;
}

/* ===========================================================================
 * Capture driver
 * ======================================================================== */

struct indrv {
  struct lkac_in i;
  pthread_t th;
  int wake_rd, wake_wr;
  volatile int stop;
  pthread_mutex_t mu;
  uint64_t deliveries;
  uint64_t frames;
  uint64_t silent_quanta;
  uint64_t glitches;
  uint64_t glitch_ns;
  uint64_t last_ts;
  int backwards;
  int discontinuities; /* data quanta not following the previous one */
  int ts_errors;       /* data quanta whose time is off by more than 1 ms */
  uint64_t max_ts_err;
  int64_t expect_pos;  /* position the next data quantum should start at */
};

static void ind_deliver(void* ctx, const float* data, uint32_t frames,
                        uint64_t ts, uint32_t glitches, uint64_t glitch_ns) {
  struct indrv* d = ctx;
  uint32_t ch = d->i.cfg.channels;
  int silent = 1;

  pthread_mutex_lock(&d->mu);
  for (uint32_t k = 0; k < frames * ch; k++)
    if (data[k] != 0.0f)
      silent = 0;
  d->deliveries++;
  d->frames += frames;
  d->glitches += glitches;
  d->glitch_ns += glitch_ns;
  if (d->last_ts && ts <= d->last_ts)
    d->backwards++;
  d->last_ts = ts;
  if (silent && d->deliveries > 1) {
    d->silent_quanta++;
    d->expect_pos = -1;
  } else {
    /* mono carries the position modulo 4096 only */
    uint64_t mod = ch > 1 ? 4096ull * 4096ull : 4096ull;
    uint64_t pos = cap_pos_of(data, ch);
    /* frames within the quantum are consecutive */
    for (uint32_t k = 1; k < frames; k++) {
      if (cap_pos_of(data + k * ch, ch) != (pos + k) % mod) {
        d->discontinuities++;
        break;
      }
    }
    if (d->expect_pos >= 0 && (uint64_t)d->expect_pos % mod != pos)
      d->discontinuities++;
    d->expect_pos = (int64_t)(pos + frames);
    if (ch < 2) {
      pthread_mutex_unlock(&d->mu);
      return;
    }
    /* the fake records frame `pos' at cap_start + (pos - start)/rate; the
     * check is against the fake's clock through the connection in use */
    pthread_mutex_lock(&g_fake.mu);
    for (int k = 0; k < g_fake.nc; k++) {
      struct fconn* c = g_fake.c[k];
      if (c->cap_open && c->cap_running && pos >= c->cap_start_pos &&
          pos < c->cap_pos) {
        uint64_t want =
            c->cap_start_ns + fk_frames_ns(pos - c->cap_start_pos, c->cap_rate);
        uint64_t err = want > ts ? want - ts : ts - want;
        if (err > d->max_ts_err)
          d->max_ts_err = err;
        if (err > MS)
          d->ts_errors++;
        break;
      }
    }
    pthread_mutex_unlock(&g_fake.mu);
  }
  pthread_mutex_unlock(&d->mu);
}

static void* ind_thread(void* arg) {
  struct indrv* d = arg;
  while (!d->stop)
    lkac_in_step(&d->i, d->wake_rd, 100);
  return NULL;
}

static int ind_init(struct indrv* d, uint32_t rate, uint32_t channels) {
  struct lkac_in_params p = {rate, channels, rate / 100, 0};
  int r;

  memset(d, 0, sizeof(*d));
  d->expect_pos = -1;
  pthread_mutex_init(&d->mu, NULL);
  r = lkac_in_init(&d->i, &p, "harness", "mic", &g_ops, ind_deliver, d);
  if (r < 0)
    return r;
  return lkac_wake_open(&d->wake_rd, &d->wake_wr);
}

static void ind_run(struct indrv* d) {
  d->stop = 0;
  pthread_create(&d->th, NULL, ind_thread, d);
}

static void ind_halt(struct indrv* d) {
  d->stop = 1;
  lkac_wake(d->wake_wr);
  pthread_join(d->th, NULL);
}

static void ind_free(struct indrv* d) {
  lkac_in_destroy(&d->i);
  lkac_wake_close(d->wake_rd, d->wake_wr);
  pthread_mutex_destroy(&d->mu);
}

/* ===========================================================================
 * Scenarios
 * ======================================================================== */

static void test_delay_model(void) {
  struct lkac_out o;
  struct lkac_out_params p = {48000, 2, 480, 40, 0};

  printf("delay model\n");
  CHECK(lkac_out_init(&o, &p, "a", NULL, &g_ops, drv_render, NULL) == 0);
  CHECK(o.cfg.role == AUD_ROLE_WEB);
  CHECK(strcmp(o.name, "a") == 0);
  /* no sample: what was written */
  o.frames_since_sample = 960;
  CHECK(lkac_out_delay_ns(&o, 0) == 20 * (int64_t)MS);
  /* 50 ms at T, 10 ms written since, 5 ms passed: 55 ms */
  o.have_sample = 1;
  o.sample_lat_ns = 50 * (int64_t)MS;
  o.sample_ts_ns = 1000 * MS;
  o.frames_since_sample = 480;
  CHECK(lkac_out_delay_ns(&o, 1005 * MS) == 55 * (int64_t)MS);
  /* a sample from the future counts as now */
  CHECK(lkac_out_delay_ns(&o, 990 * MS) == 60 * (int64_t)MS);
  /* long past: never negative */
  CHECK(lkac_out_delay_ns(&o, 2000 * MS) == 0);
  lkac_out_destroy(&o);

  /* refused parameters */
  {
    struct lkac_out_params bad = {48000, 9, 480, 40, 0};
    CHECK(lkac_out_init(&o, &bad, NULL, NULL, &g_ops, drv_render, NULL) ==
          -EINVAL);
    lkac_out_destroy(&o);
    bad.channels = 2;
    bad.quantum_frames = 0;
    CHECK(lkac_out_init(&o, &bad, NULL, NULL, &g_ops, drv_render, NULL) ==
          -EINVAL);
    lkac_out_destroy(&o);
    bad.quantum_frames = 480;
    bad.rate = 1000;
    CHECK(lkac_out_init(&o, &bad, NULL, NULL, &g_ops, drv_render, NULL) ==
          -EINVAL);
    lkac_out_destroy(&o);
  }
  /* public create/free with the default ops (nothing connects yet) */
  {
    int err = 0;
    struct lkac_out* h = lkac_out_create(&p, "x", "y", drv_render, NULL,
                                         NULL, &err);
    CHECK(h != NULL);
    lkac_out_free(h);
    p.channels = 0;
    h = lkac_out_create(&p, "x", "y", drv_render, NULL, NULL, &err);
    CHECK(h == NULL && err == -EINVAL);
  }
}

/* Heard time of rendered frame F according to the fake's play-out log. */
static int actual_heard(uint64_t f, uint64_t* out) {
  const struct playlog* l = g_fake.kept_log;
  int n = g_fake.kept_nlog;
  int lo = 0, hi = n - 1;

  if (n == 0 || f < l[0].pos || f >= l[n - 1].pos + g_fake.kept_rate / 200)
    return 0;
  while (lo < hi) {
    int mid = (lo + hi + 1) / 2;
    if (l[mid].pos <= f)
      lo = mid;
    else
      hi = mid - 1;
  }
  *out = l[lo].t + g_fake.dev_delay_ns +
         fk_frames_ns(f - l[lo].pos, g_fake.kept_rate);
  return 1;
}

static void test_playback_and_delay(void) {
  struct outdrv d;
  uint64_t t0, f, sumerr = 0, maxerr = 0;
  int n = 0;

  printf("playback, delay accuracy\n");
  fk_start();
  CHECK(drv_init(&d, 48000, 2) == 0);
  d.rec = calloc(REC_MAX, sizeof(*d.rec));
  CHECK(lkac_out_open(&d.o) == 0);
  CHECK(!d.o.degraded);
  t0 = now_ns();
  drv_start(&d);
  sleep_ms(2000);
  drv_stop(&d);
  f = drv_frames(&d);
  /* 2 s of 48 kHz rendered, give or take the start and a bit */
  CHECK_MSG(f >= 48000 * 19 / 10 && f <= 48000 * 22 / 10, "frames %llu",
            (unsigned long long)f);
  CHECK(d.o.losses == 0 && d.o.reconnects == 0);
  CHECK(d.o.latency_queries >= 30);
  /* 40 ms server buffer + 20 ms device: the delay stays in that range */
  CHECK_MSG(d.min_delay >= 0 && d.max_delay <= 90 * (int64_t)MS,
            "delay %lld..%lld ms", (long long)(d.min_delay / (int64_t)MS),
            (long long)(d.max_delay / (int64_t)MS));
  CHECK_MSG(d.glitches == 0, "glitches %llu", (unsigned long long)d.glitches);
  lkac_out_destroy(&d.o); /* closes: the fake keeps the play-out log */
  d.o.buf = NULL;
  sleep_ms(50);
  pthread_mutex_lock(&g_fake.mu);
  for (int k = 0; k < d.nrec; k++) {
    uint64_t act, err;
    if (!actual_heard(d.rec[k].first_frame, &act))
      continue;
    err = act > d.rec[k].heard_ns ? act - d.rec[k].heard_ns
                                  : d.rec[k].heard_ns - act;
    sumerr += err;
    if (err > maxerr)
      maxerr = err;
    n++;
  }
  CHECK_MSG(g_fake.kept_underruns == 0, "underruns %u", g_fake.kept_underruns);
  pthread_mutex_unlock(&g_fake.mu);
  CHECK_MSG(n >= 150, "%d quanta checked", n);
  if (n) {
    printf("  %d quanta: mean |error| %.2f ms, max %.2f ms, delay %.1f..%.1f "
           "ms\n",
           n, (double)sumerr / n / 1e6, (double)maxerr / 1e6,
           (double)d.min_delay / 1e6, (double)d.max_delay / 1e6);
    /* the fake's device takes 5 ms periods: the prediction is within one
     * period plus scheduling noise */
    CHECK_MSG(sumerr / (uint64_t)n <= 4 * MS, "mean error %.2f ms",
              (double)sumerr / n / 1e6);
    CHECK_MSG(maxerr <= 15 * MS, "max error %.2f ms", (double)maxerr / 1e6);
  }
  CHECK(fk_get(&g_fake.violations) == 0);
  (void)t0;
  drv_free(&d);
  fk_stop();
}

static void test_underrun_glitch(void) {
  struct outdrv d;

  printf("underrun reported as glitch, stop/start\n");
  fk_start();
  CHECK(drv_init(&d, 48000, 2) == 0);
  d.stall_at_call = 60;
  d.stall_ms = 120;
  CHECK(lkac_out_open(&d.o) == 0);
  drv_start(&d);
  sleep_ms(1500);
  drv_stop(&d);
  CHECK_MSG(d.glitches >= 1, "glitches %llu", (unsigned long long)d.glitches);
  CHECK_MSG(d.glitch_ns >= 10 * MS, "glitch %llu ns",
            (unsigned long long)d.glitch_ns);
  CHECK(d.o.losses == 0);
  printf("  %llu glitch(es), %.1f ms reported\n",
         (unsigned long long)d.glitches, (double)d.glitch_ns / 1e6);

  /* Stopped: the service sees the stream paused and empty. */
  sleep_ms(30);
  pthread_mutex_lock(&g_fake.mu);
  CHECK(g_fake.nc == 1 && g_fake.c[0]->paused && g_fake.c[0]->fill == 0);
  pthread_mutex_unlock(&g_fake.mu);

  /* Start again: rendering goes on, no new glitch from the stop. */
  {
    uint64_t f0 = drv_frames(&d), g0 = d.glitches;
    d.stall_at_call = 0;
    drv_start(&d);
    sleep_ms(500);
    drv_stop(&d);
    CHECK(drv_frames(&d) - f0 >= 48000 * 4 / 10);
    CHECK_MSG(d.glitches == g0, "glitches %llu -> %llu",
              (unsigned long long)g0, (unsigned long long)d.glitches);
  }
  CHECK(fk_get(&g_fake.violations) == 0);
  drv_free(&d);
  fk_stop();
}

static void test_restart(void) {
  struct outdrv d;
  uint64_t f0, f1, t_down, t_lost;
  int a0;

  printf("service restart: silent rendering, reconnect, backoff\n");
  fk_start();
  CHECK(drv_init(&d, 48000, 2) == 0);
  CHECK(lkac_out_open(&d.o) == 0);
  drv_start(&d);
  sleep_ms(500);
  a0 = fk_get(&g_fake.attempts);
  CHECK(a0 == 1);

  /* Down for 2.5 s: one attempt after 1 s fails, the next after 2 more
   * seconds succeeds. */
  f0 = drv_frames(&d);
  t_down = now_ns();
  fk_down();
  sleep_ms(2500);
  fk_up();
  f1 = drv_frames(&d);
  /* rendering went on by the clock all along */
  CHECK_MSG(f1 - f0 >= 48000 * 23 / 10 && f1 - f0 <= 48000 * 27 / 10,
            "rendered %llu frames in 2.5 s while away",
            (unsigned long long)(f1 - f0));
  sleep_ms(1500);
  CHECK(d.o.losses == 1);
  CHECK(d.o.reconnects == 1);
  CHECK(!d.o.degraded);
  pthread_mutex_lock(&g_fake.mu);
  CHECK_MSG(g_fake.attempts == 3, "%d attempts", g_fake.attempts);
  if (g_fake.attempts >= 3) {
    uint64_t gap1 = g_fake.attempt_ns[2] - g_fake.attempt_ns[1];
    uint64_t first = g_fake.attempt_ns[1] - t_down;
    t_lost = g_fake.attempt_ns[1];
    printf("  first attempt %.0f ms after the loss, next %.0f ms later\n",
           (double)first / 1e6, (double)gap1 / 1e6);
    CHECK_MSG(first >= 900 * MS && first <= 1300 * MS, "first %.0f ms",
              (double)first / 1e6);
    CHECK_MSG(gap1 >= 1900 * MS && gap1 <= 2300 * MS, "gap %.0f ms",
              (double)gap1 / 1e6);
    (void)t_lost;
  }
  /* back: the new stream gets the data */
  CHECK(g_fake.nc == 1 && g_fake.c[0]->received_frames >= 48000 / 2);
  pthread_mutex_unlock(&g_fake.mu);
  drv_stop(&d);
  CHECK(fk_get(&g_fake.violations) == 0);
  drv_free(&d);
  fk_stop();
}

static void test_absent_refused_hang(void) {
  struct outdrv d;

  printf("service absent at open, refused stream, hung service\n");
  fk_start();
  fk_set(&g_fake.up, 0);
  CHECK(drv_init(&d, 44100, 2) == 0);
  CHECK(lkac_out_open(&d.o) == 0); /* plays silently, connects later */
  CHECK(d.o.degraded);
  drv_start(&d);
  sleep_ms(300);
  fk_up();
  sleep_ms(1200);
  CHECK(!d.o.degraded && d.o.reconnects == 1);
  drv_stop(&d);
  CHECK(drv_frames(&d) >= 44100 * 13 / 10);
  drv_free(&d);

  /* The service refuses the stream (too many): Open fails, no retrying. */
  fk_set(&g_fake.refuse_open, 1);
  CHECK(drv_init(&d, 48000, 2) == 0);
  CHECK(lkac_out_open(&d.o) == -EBUSY);
  CHECK(!d.o.degraded);
  drv_free(&d);
  fk_set(&g_fake.refuse_open, 0);

  /* Hung: the device takes nothing, so no credit comes back.  After 4 s
   * the engine gives up on the connection and reconnects. */
  CHECK(drv_init(&d, 48000, 2) == 0);
  CHECK(lkac_out_open(&d.o) == 0);
  drv_start(&d);
  sleep_ms(300);
  fk_set(&g_fake.hang, 1);
  sleep_ms(4500);
  CHECK_MSG(d.o.losses == 1, "losses %llu", (unsigned long long)d.o.losses);
  fk_set(&g_fake.hang, 0);
  sleep_ms(1500);
  CHECK(d.o.reconnects == 1 && !d.o.degraded);
  drv_stop(&d);
  /* no room while hung (about 4 s), then on the clock and connected
   * again: about 2.3 s of 6.3 s */
  CHECK_MSG(drv_frames(&d) >= 48000 * 19 / 10 &&
                drv_frames(&d) <= 48000 * 30 / 10,
            "frames %llu", (unsigned long long)drv_frames(&d));
  CHECK(fk_get(&g_fake.violations) == 0);
  drv_free(&d);
  fk_stop();
}

#define MANY 16

static void test_many_streams(void) {
  static struct outdrv d[MANY];
  static struct indrv in[4];
  uint64_t under = 0;

  printf("%d playback + 4 capture streams at once\n", MANY);
  fk_start();
  for (int k = 0; k < MANY; k++) {
    CHECK(drv_init(&d[k], k % 2 ? 44100 : 48000, (uint32_t)(1 + k % 2)) == 0);
    CHECK(lkac_out_open(&d[k].o) == 0);
  }
  for (int k = 0; k < 4; k++) {
    CHECK(ind_init(&in[k], 16000u * (uint32_t)(1 + k % 3), 2) == 0);
    CHECK(lkac_in_open(&in[k].i) == 0);
    CHECK(lkac_in_start(&in[k].i) == 0);
    ind_run(&in[k]);
  }
  for (int k = 0; k < MANY; k++)
    drv_start(&d[k]);
  sleep_ms(1500);
  for (int k = 0; k < MANY; k++)
    drv_stop(&d[k]);
  for (int k = 0; k < 4; k++) {
    ind_halt(&in[k]);
    lkac_in_stop(&in[k].i);
  }
  pthread_mutex_lock(&g_fake.mu);
  for (int k = 0; k < g_fake.nc; k++)
    under += g_fake.c[k]->underruns;
  pthread_mutex_unlock(&g_fake.mu);
  for (int k = 0; k < MANY; k++) {
    uint64_t rate = d[k].o.cfg.rate, f = drv_frames(&d[k]);
    CHECK_MSG(f >= rate * 13 / 10 && f <= rate * 17 / 10,
              "stream %d: %llu frames", k, (unsigned long long)f);
    CHECK(d[k].o.losses == 0);
  }
  for (int k = 0; k < 4; k++) {
    uint64_t rate = in[k].i.cfg.rate;
    CHECK_MSG(in[k].frames >= rate * 12 / 10 && in[k].frames <= rate * 16 / 10,
              "capture %d: %llu frames", k, (unsigned long long)in[k].frames);
    CHECK(in[k].discontinuities == 0 && in[k].backwards == 0);
    CHECK(in[k].silent_quanta == 0);
  }
  printf("  %llu underrun(s) over %d streams\n", (unsigned long long)under,
         MANY);
  CHECK_MSG(under <= 2, "underruns %llu", (unsigned long long)under);
  CHECK(fk_get(&g_fake.violations) == 0);
  for (int k = 0; k < MANY; k++)
    drv_free(&d[k]);
  for (int k = 0; k < 4; k++)
    ind_free(&in[k]);
  fk_stop();
}

static void test_capture(void) {
  struct indrv d;

  printf("capture: times, continuity, dropped data\n");
  fk_start();
  CHECK(ind_init(&d, 48000, 2) == 0);
  CHECK(lkac_in_open(&d.i) == 0);
  CHECK(lkac_in_start(&d.i) == 0);
  ind_run(&d);
  sleep_ms(1000);
  pthread_mutex_lock(&d.mu);
  CHECK_MSG(d.frames >= 48000 * 8 / 10 && d.frames <= 48000 * 11 / 10,
            "frames %llu", (unsigned long long)d.frames);
  CHECK(d.discontinuities == 0 && d.backwards == 0 && d.glitches == 0);
  CHECK_MSG(d.ts_errors == 0, "%d capture times off, max %.3f ms",
            d.ts_errors, (double)d.max_ts_err / 1e6);
  printf("  capture times: max error %.3f ms\n", (double)d.max_ts_err / 1e6);
  pthread_mutex_unlock(&d.mu);

  /* the service drops three chunks: one glitch of 30 ms, one jump */
  fk_set(&g_fake.drop_capture, 3);
  sleep_ms(300);
  pthread_mutex_lock(&d.mu);
  CHECK_MSG(d.glitches == 1, "glitches %llu", (unsigned long long)d.glitches);
  CHECK_MSG(d.glitch_ns >= 30 * MS && d.glitch_ns <= 41 * MS, "%.1f ms",
            (double)d.glitch_ns / 1e6);
  CHECK_MSG(d.discontinuities == 1, "discontinuities %d", d.discontinuities);
  CHECK(d.backwards == 0 && d.silent_quanta == 0);
  pthread_mutex_unlock(&d.mu);

  /* Stop and start: no stale data after the start. */
  ind_halt(&d);
  lkac_in_stop(&d.i);
  sleep_ms(100);
  pthread_mutex_lock(&d.mu);
  d.expect_pos = -1;
  d.discontinuities = 0;
  d.glitches = 0;
  pthread_mutex_unlock(&d.mu);
  CHECK(lkac_in_start(&d.i) == 0);
  ind_run(&d);
  sleep_ms(300);
  ind_halt(&d);
  lkac_in_stop(&d.i);
  CHECK(d.discontinuities == 0 && d.backwards == 0);
  CHECK(fk_get(&g_fake.violations) == 0);
  ind_free(&d);
  fk_stop();
}

static void test_capture_restart(void) {
  struct indrv d;
  uint64_t f0, s0;

  printf("capture across a service restart, no capture device\n");
  fk_start();
  CHECK(ind_init(&d, 16000, 1) == 0);
  CHECK(lkac_in_open(&d.i) == 0);
  CHECK(lkac_in_start(&d.i) == 0);
  ind_run(&d);
  sleep_ms(400);
  f0 = d.frames;
  fk_down();
  sleep_ms(1600);
  fk_up();
  sleep_ms(2500);
  ind_halt(&d);
  lkac_in_stop(&d.i);
  s0 = d.silent_quanta;
  /* 1.6 s away: 0.5 s without anything, then silence on the clock until
   * the reconnect (1 s after the loss, the service is still down; 2 s
   * later it is back) */
  printf("  %llu silent quanta, %llu reconnect(s), %llu glitch(es)\n",
         (unsigned long long)s0, (unsigned long long)d.i.reconnects,
         (unsigned long long)d.glitches);
  CHECK_MSG(s0 >= 100, "silent quanta %llu", (unsigned long long)s0);
  CHECK(d.i.losses == 1 && d.i.reconnects == 1 && !d.i.degraded);
  CHECK(d.backwards == 0);
  CHECK(d.glitches >= 1);
  /* about 4.1 s of capture, real or silent; data again at the end */
  CHECK_MSG(d.frames - f0 >= 16000 * 25 / 10, "frames %llu",
            (unsigned long long)(d.frames - f0));
  CHECK(d.expect_pos >= 0);
  ind_free(&d);

  /* No capture device: start fails with ENODEV. */
  fk_set(&g_fake.no_capture, 1);
  CHECK(ind_init(&d, 48000, 2) == 0);
  CHECK(lkac_in_open(&d.i) == 0);
  CHECK(lkac_in_start(&d.i) == -ENODEV);
  ind_free(&d);
  fk_set(&g_fake.no_capture, 0);

  /* Service down at open: the open fails (getUserMedia reports it). */
  fk_set(&g_fake.up, 0);
  CHECK(ind_init(&d, 48000, 2) == 0);
  CHECK(lkac_in_open(&d.i) == -ECONNREFUSED);
  ind_free(&d);
  CHECK(fk_get(&g_fake.violations) == 0);
  fk_stop();
}

int main(int argc, char** argv) {
  g_verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
  test_delay_model();
  test_playback_and_delay();
  test_underrun_glitch();
  test_restart();
  test_absent_refused_hang();
  test_many_streams();
  test_capture();
  test_capture_restart();
  printf("chromium audio: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
