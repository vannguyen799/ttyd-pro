// --persist: detachable PTY sessions.
//
// Upstream ttyd ties a process to the WebSocket that started it and kills it
// when that socket closes. Here a process belongs to a named session in a
// server-side registry instead, and clients come and go:
//
//   attach    the first JSON_DATA of a client finds the session its URL names,
//             creating it if needed, and links the client to it. The client is
//             first sent a terminal reset, the terminal modes in force where
//             the replay starts, and then the session's buffered output.
//   detach    a closed socket unlinks its client. The last one leaving starts
//             the idle timer (--persist-idle, or the session's own idle:).
//   exit      the process ending closes every client once it has been sent the
//             remaining output, and removes the session. An agent session
//             (claude:/codex:) instead carries on with the default command,
//             like ttyd-session.sh's `<agent>; exec $SHELL`.
//   kill      restart, the idle reaper and --once take a session out of the
//             registry at once (so the name is free for a new one), close its
//             clients with 1001 so the UI reconnects, and signal the process;
//             the struct itself goes when the process is reaped.
//
// Output goes into a per-session ring buffer addressed by absolute byte
// offsets. Every client keeps its own offset into it, so one output stream
// serves any number of clients at their own pace.
//
// Flow control. Upstream reads one chunk, hands it to the only client and reads
// the next once that client has written it, and the client's PAUSE stops the
// reads altogether — back-pressure all the way to the program. With several
// clients one slow (or paused, or backgrounded) tab must not freeze the
// terminal for everyone, so the PTY is read as long as at least one attached
// client is keeping up: not paused, and fewer than `high_water` bytes behind.
// A single client therefore still throttles the program exactly as before,
// while among several the fastest sets the pace. A client that falls so far
// behind that the ring has overwritten its position is not dropped: it skips
// ahead and gets a reset plus a fresh replay of the ring, which is what a
// reconnect would show it anyway. With no client attached the PTY is drained
// freely into the ring, as tmux would.

#include <errno.h>
#include <json.h>
#include <libwebsockets.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "persist.h"
#include "pty.h"
#include "server.h"
#include "utils.h"
#include "compat.h"

// Largest piece of output sent in one WebSocket message.
#define CHUNK_MAX (32 * 1024)
// Room for the reset + terminal modes sent ahead of a replay.
#define PREFIX_MAX 192
// How far into the ring a replay may skip looking for a line start.
#define REPLAY_SKIP_MAX 4096
// How long a killed session gets before SIGKILL.
#define KILL_GRACE_MS 5000
// Rows-1 then back: how long the shrunk size is held so the program sees two
// SIGWINCHes rather than one coalesced no-op.
#define NUDGE_MS 50

// ---------------------------------------------------------------------------
// Terminal modes
//
// A replay that starts mid-stream misses the escape sequences that switched on
// bracketed paste, mouse reporting or the alternate screen — after which a
// paste into Claude Code submits line by line. So the DEC private modes worth
// restoring are tracked twice: over the bytes the ring evicts (the state where
// a replay starts) and over everything written (the state now, used to decide
// whether a full-screen program needs a redraw).

typedef struct {
  uint8_t state;
  uint8_t nparams;
  uint32_t params[8];
  uint32_t modes;  // bit i set: tracked_modes[i] is on
} mode_tracker;

enum { MT_GROUND, MT_ESC, MT_CSI, MT_PRIV };

// Alternate screen first, so it is entered before anything else is restored.
static const uint16_t tracked_modes[] = {47, 1047, 1049, 1, 25, 1000, 1002, 1003, 1004, 1005, 1006, 1015, 2004};
#define TRACKED_COUNT (sizeof(tracked_modes) / sizeof(tracked_modes[0]))
#define MODES_ALT_SCREEN 0x7u
#define MODES_DEFAULT (1u << 4)  // only the cursor (25) is on after a reset

static void modes_reset(mode_tracker *t) {
  memset(t, 0, sizeof(*t));
  t->modes = MODES_DEFAULT;
}

static void modes_apply(mode_tracker *t, bool on) {
  for (int i = 0; i < t->nparams; i++) {
    for (size_t m = 0; m < TRACKED_COUNT; m++) {
      if (t->params[i] != tracked_modes[m]) continue;
      if (on)
        t->modes |= 1u << m;
      else
        t->modes &= ~(1u << m);
    }
  }
}

// Just enough of a VT parser to see `ESC [ ? Pm h|l` and `ESC c`, carried
// across calls since a sequence may straddle two reads.
static void modes_feed(mode_tracker *t, const char *buf, size_t len) {
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)buf[i];
    switch (t->state) {
      case MT_GROUND: {
        const char *esc = memchr(buf + i, 0x1b, len - i);
        if (esc == NULL) return;
        i = (size_t)(esc - buf);
        t->state = MT_ESC;
      } break;
      case MT_ESC:
        if (c == '[')
          t->state = MT_CSI;
        else if (c == 'c')
          modes_reset(t);
        else if (c != 0x1b)
          t->state = MT_GROUND;
        break;
      case MT_CSI:
        if (c == '?') {
          t->state = MT_PRIV;
          t->nparams = 1;
          t->params[0] = 0;
        } else {
          t->state = c == 0x1b ? MT_ESC : MT_GROUND;
        }
        break;
      case MT_PRIV:
        if (c >= '0' && c <= '9') {
          uint32_t *p = &t->params[t->nparams - 1];
          if (*p < 100000) *p = *p * 10 + (c - '0');
        } else if (c == ';') {
          if (t->nparams < 8) t->params[t->nparams++] = 0;
        } else {
          if (c == 'h' || c == 'l') modes_apply(t, c == 'h');
          t->state = c == 0x1b ? MT_ESC : MT_GROUND;
        }
        break;
    }
  }
}

// A full reset, then whatever differs from a freshly reset terminal.
static size_t modes_prefix(const mode_tracker *t, char *out, size_t max) {
  size_t n = (size_t)snprintf(out, max, "\x1b" "c");
  for (size_t m = 0; m < TRACKED_COUNT && n < max; m++) {
    uint32_t bit = 1u << m;
    if ((t->modes & bit) == (MODES_DEFAULT & bit)) continue;
    n += (size_t)snprintf(out + n, max - n, "\x1b[?%u%c", tracked_modes[m], (t->modes & bit) ? 'h' : 'l');
  }
  return n < max ? n : max - 1;
}

// ---------------------------------------------------------------------------
// Sessions

typedef struct {
  char *data;
  size_t cap;
  uint64_t tail;  // absolute offset of the oldest byte still held
  uint64_t head;  // absolute offset one past the newest byte
} ring_t;

struct persist_session {
  char name[PERSIST_NAME_MAX + 1];
  char user[30];  // TTYD_USER of whoever created it, reused on respawn
  char *cwd;
  char **argv;    // what runs now; owned strings, NULL-terminated
  bool agent;     // claude:/codex: — run the default command once it exits

  pty_process *process;
  int pid;
  bool reading;
  bool eof;
  bool killed;  // out of the registry, process signalled
  bool dead;    // process gone; clients are flushed, then closed
  bool nudge;   // a rows-1 resize is waiting to be undone
  bool freeing;
  int close_status;

  ring_t ring;
  mode_tracker start_modes;  // modes in force at ring.tail
  mode_tracker live_modes;   // modes in force at ring.head

  struct pss_tty *clients;
  int client_count;
  struct pss_tty *size_owner;
  uint16_t columns, rows;

  int idle;  // own reap threshold in seconds, -1 = --persist-idle
  bool noreap;
  int64_t created_at, last_activity;  // epoch ms

  uv_timer_t timer;  // idle reap; once killed, the SIGKILL deadline
  uv_timer_t aux;    // deferred read start (ConPTY), nudge undo
  int open_handles;

  struct persist_session *next;
};
typedef struct persist_session persist_session;

static persist_session *sessions = NULL;
static int live_processes = 0;

static int64_t now_ms(void) {
  uv_timeval64_t tv;
  if (uv_gettimeofday(&tv) != 0) return 0;
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static size_t high_water(persist_session *s) {
  size_t high = s->ring.cap / 4;
  return high > 256 * 1024 ? 256 * 1024 : high;
}

static void ring_evict(persist_session *s, uint64_t count) {
  ring_t *r = &s->ring;
  while (count > 0) {
    size_t off = (size_t)(r->tail % r->cap);
    size_t chunk = r->cap - off;
    if (chunk > count) chunk = (size_t)count;
    modes_feed(&s->start_modes, r->data + off, chunk);
    r->tail += chunk;
    count -= chunk;
  }
}

static void ring_write(persist_session *s, const char *buf, size_t n) {
  ring_t *r = &s->ring;
  if (n > r->cap) {  // only the newest cap bytes can be kept
    size_t skip = n - r->cap;
    ring_evict(s, r->head - r->tail);
    modes_feed(&s->start_modes, buf, skip);
    r->head += skip;
    r->tail = r->head;
    buf += skip;
    n = r->cap;
  }
  uint64_t held = r->head - r->tail + n;
  if (held > r->cap) ring_evict(s, held - r->cap);

  size_t off = (size_t)(r->head % r->cap);
  size_t first = r->cap - off < n ? r->cap - off : n;
  memcpy(r->data + off, buf, first);
  memcpy(r->data, buf + first, n - first);
  r->head += n;
}

static char ring_byte(ring_t *r, uint64_t o) { return r->data[o % r->cap]; }

// Where a replay starts, and the modes in force there. Everything if nothing
// was ever evicted. Otherwise the oldest byte may sit in the middle of a UTF-8
// sequence or an escape sequence, so skip to the next line start — or, with no
// line break close by, at least past UTF-8 continuation bytes.
static uint64_t replay_origin(persist_session *s, mode_tracker *modes) {
  ring_t *r = &s->ring;
  uint64_t o = r->tail;
  *modes = s->start_modes;
  if (r->tail == 0) return o;

  uint64_t limit = r->head - r->tail > REPLAY_SKIP_MAX ? r->tail + REPLAY_SKIP_MAX : r->head;
  for (; o < limit; o++) {
    if (ring_byte(r, o) == '\n') break;
  }
  if (o < limit) {
    o++;
  } else {
    o = r->tail;
    while (o < r->head && o < r->tail + 4 && ((unsigned char)ring_byte(r, o) & 0xC0) == 0x80) o++;
  }
  for (uint64_t i = r->tail; i < o; i++) {
    char c = ring_byte(r, i);
    modes_feed(modes, &c, 1);
  }
  return o;
}

static void session_unlink(persist_session *s) {
  for (persist_session **p = &sessions; *p != NULL; p = &(*p)->next) {
    if (*p == s) {
      *p = s->next;
      s->next = NULL;
      return;
    }
  }
}

static persist_session *session_find(const char *name) {
  for (persist_session *s = sessions; s != NULL; s = s->next) {
    if (strcmp(s->name, name) == 0) return s;
  }
  return NULL;
}

static void free_argv(char **argv) {
  if (argv == NULL) return;
  for (char **p = argv; *p != NULL; p++) free(*p);
  free(argv);
}

static void session_handle_closed(uv_handle_t *handle) {
  persist_session *s = (persist_session *)handle->data;
  if (--s->open_handles > 0) return;
  free(s->ring.data);
  free(s->cwd);
  free_argv(s->argv);
  free(s);
}

// Only once the process is gone and no client points here any more.
static void session_free(persist_session *s) {
  if (s->freeing) return;
  s->freeing = true;
  session_unlink(s);
  uv_close((uv_handle_t *)&s->timer, session_handle_closed);
  uv_close((uv_handle_t *)&s->aux, session_handle_closed);
}

static void session_resize(persist_session *s, uint16_t columns, uint16_t rows) {
  if (columns == 0 || rows == 0) return;
  if (columns == s->columns && rows == s->rows) return;
  s->columns = columns;
  s->rows = rows;
  if (s->process == NULL) return;
  s->process->columns = columns;
  s->process->rows = rows;
  pty_resize(s->process);
}

static void aux_cb(uv_timer_t *timer);

// Shrink by a row and grow back, so a full-screen program redraws for a client
// that has just been handed a replay of what it drew long ago.
static void session_nudge(persist_session *s) {
  if (s->process == NULL || s->rows < 2) return;
  s->process->rows = s->rows - 1;
  pty_resize(s->process);
  s->process->rows = s->rows;
  s->nudge = true;
  uv_timer_start(&s->aux, aux_cb, NUDGE_MS, 0);
}

static void read_alloc_cb(uv_handle_t *unused, size_t suggested_size, uv_buf_t *buf) {
  buf->base = xmalloc(suggested_size);
  buf->len = suggested_size;
}

static void session_flow(persist_session *s);

static void session_output(persist_session *s, const char *buf, size_t n) {
  ring_write(s, buf, n);
  modes_feed(&s->live_modes, buf, n);
  s->last_activity = now_ms();
  for (struct pss_tty *c = s->clients; c != NULL; c = c->session_next) {
    lws_callback_on_writable(c->wsi);
  }
}

static void read_cb(uv_stream_t *stream, ssize_t n, const uv_buf_t *buf) {
  persist_session *s = (persist_session *)stream->data;
  if (n > 0) {
    session_output(s, buf->base, (size_t)n);
  } else if (n < 0 && n != UV_ENOBUFS) {
    uv_read_stop(stream);
    s->reading = false;
    s->eof = true;
  }
  if (buf->base != NULL) free(buf->base);
  if (n > 0) session_flow(s);
}

static void read_start(persist_session *s) {
  uv_stream_t *out = (uv_stream_t *)s->process->out;
  out->data = s;
  int err = uv_read_start(out, read_alloc_cb, read_cb);
  if (err == 0 || err == UV_EALREADY) {
    s->reading = true;
  } else if (err == UV_ENOTCONN) {
    // A ConPTY pipe connects asynchronously (see pty.c) and refuses reads
    // until it has; that is a loop iteration away.
    uv_timer_start(&s->aux, aux_cb, 10, 0);
  } else {
    lwsl_err("session %s: uv_read_start: %s\n", s->name, uv_strerror(err));
  }
}

// Read while at least one attached client keeps up, or freely with none.
static void session_flow(persist_session *s) {
  if (s->process == NULL || s->eof) return;

  bool want = s->clients == NULL;
  for (struct pss_tty *c = s->clients; c != NULL && !want; c = c->session_next) {
    if (!c->paused && s->ring.head - c->sent < high_water(s)) want = true;
  }

  if (want && !s->reading) {
    read_start(s);
  } else if (!want && s->reading) {
    uv_read_stop((uv_stream_t *)s->process->out);
    s->reading = false;
  }
}

static void aux_cb(uv_timer_t *timer) {
  persist_session *s = (persist_session *)timer->data;
  session_flow(s);
  if (s->nudge) {
    s->nudge = false;
    if (s->process != NULL) pty_resize(s->process);
  }
}

static void timer_cb(uv_timer_t *timer);

// Take the session out of the registry and end it. Clients are closed with
// 1001 so the UI reconnects — to a new session, if one is opened under the
// same name meanwhile.
static void session_kill(persist_session *s, int status) {
  session_unlink(s);
  s->killed = true;
  uv_timer_stop(&s->timer);

  struct pss_tty *c = s->clients;
  while (c != NULL) {
    struct pss_tty *next = c->session_next;
    c->session = NULL;
    c->session_next = NULL;
    c->lws_close_status = status;
    lws_callback_on_writable(c->wsi);
    c = next;
  }
  s->clients = NULL;
  s->client_count = 0;
  s->size_owner = NULL;

  if (s->process == NULL) {
    session_free(s);
    return;
  }
  lwsl_notice("session %s: killing process, pid: %d\n", s->name, s->pid);
  pty_kill(s->process, server->sig_code);
  uv_timer_start(&s->timer, timer_cb, KILL_GRACE_MS, 0);
}

static void timer_cb(uv_timer_t *timer) {
  persist_session *s = (persist_session *)timer->data;
  if (s->killed) {
    if (s->process != NULL) {
      lwsl_warn("session %s: process %d ignored the close signal, sending SIGKILL\n", s->name, s->pid);
      pty_kill(s->process, SIGKILL);
    }
    return;
  }
  if (s->client_count > 0) return;
  lwsl_notice("session %s: idle with no clients, closing it\n", s->name);
  session_kill(s, LWS_CLOSE_STATUS_GOINGAWAY);
}

static int idle_seconds(persist_session *s) {
  if (s->noreap) return 0;
  return s->idle >= 0 ? s->idle : server->persist_idle;
}

static void idle_arm(persist_session *s) {
  int idle = idle_seconds(s);
  if (idle <= 0) return;
  uv_timer_start(&s->timer, timer_cb, (uint64_t)idle * 1000, 0);
}

// ---------------------------------------------------------------------------
// Spawning

static char **build_env(persist_session *s) {
  int i = 0;
  char **envp = xmalloc(4 * sizeof(char *));

  envp[i] = xmalloc(36);
  snprintf(envp[i], 36, "TERM=%s", server->terminal_type);
  i++;

  if (strlen(s->user) > 0) {
    envp[i] = xmalloc(40);
    snprintf(envp[i], 40, "TTYD_USER=%s", s->user);
    i++;
  }

  size_t len = sizeof("TTYD_SESSION=") + strlen(s->name);
  envp[i] = xmalloc(len);
  snprintf(envp[i], len, "TTYD_SESSION=%s", s->name);
  i++;

  envp[i] = NULL;
  return envp;
}

static void process_read_cb(pty_process *process, pty_buf_t *buf, bool eof) {
  // Never called: persist reads the pipe itself (read_cb above), since pty.c's
  // reader stops after every chunk to wait for its single client.
  pty_buf_free(buf);
}

static bool session_spawn(persist_session *s);

static void process_exit_cb(pty_process *process) {
  persist_session *s = (persist_session *)process->ctx;

#ifndef _WIN32
  // Whatever the program printed last may still sit in the PTY: libuv only
  // reads when told the fd is readable, and the exit raced that.
  if (!s->killed) {
    char buf[4096];
    ssize_t n;
    while ((n = read(process->pty, buf, sizeof(buf))) > 0) session_output(s, buf, (size_t)n);
  }
#endif

  live_processes--;
  s->process = NULL;
  s->reading = false;
  lwsl_notice("session %s: process exited with code %d, pid: %d\n", s->name, process->exit_code, s->pid);
  s->pid = 0;

  if (!s->killed && s->agent && !force_exit) {
    s->agent = false;
    free_argv(s->argv);
    s->argv = xmalloc((server->argc + 1) * sizeof(char *));
    for (int i = 0; i < server->argc; i++) s->argv[i] = strdup(server->argv[i]);
    s->argv[server->argc] = NULL;
    if (session_spawn(s)) return;
  }

  if (!s->killed) {
    session_unlink(s);
    s->dead = true;
    s->close_status =
        process->exit_code == 0 ? LWS_CLOSE_STATUS_NORMAL : LWS_CLOSE_STATUS_UNEXPECTED_CONDITION;
    for (struct pss_tty *c = s->clients; c != NULL; c = c->session_next) {
      lws_callback_on_writable(c->wsi);
    }
  }
  if (s->client_count == 0) session_free(s);

  if (force_exit && live_processes == 0) exit(0);
}

static void spawn_failed(pty_process *process) {
#ifdef _WIN32
  process_free(process);
#else
  // process_free() assumes a spawned process: it closes process->pty (still
  // 0, i.e. stdin) and joins a wait thread that was never started.
  free(process->argv);
  free(process->cwd);
  for (char **p = process->envp; *p; p++) free(*p);
  free(process->envp);
#endif
  free(process);
}

static bool session_spawn(persist_session *s) {
  int argc = 0;
  while (s->argv[argc] != NULL) argc++;
  // process_free() frees the array, not the strings: those stay the session's.
  char **argv = xmalloc((argc + 1) * sizeof(char *));
  memcpy(argv, s->argv, (argc + 1) * sizeof(char *));

  pty_process *process = process_init((void *)s, server->loop, argv, build_env(s));
  if (s->cwd != NULL) process->cwd = strdup(s->cwd);
  if (s->columns > 0) process->columns = s->columns;
  if (s->rows > 0) process->rows = s->rows;
  if (pty_spawn(process, process_read_cb, process_exit_cb) != 0) {
    lwsl_err("session %s: pty_spawn: %d (%s)\n", s->name, errno, strerror(errno));
    spawn_failed(process);
    return false;
  }

  s->process = process;
  s->pid = process->pid;
  s->eof = false;
  s->reading = false;
  live_processes++;
  lwsl_notice("session %s: started process, pid: %d\n", s->name, s->pid);
  session_flow(s);
  return true;
}

// ---------------------------------------------------------------------------
// Routing — the URL grammar of deploy/scripts/ttyd-session.sh

typedef struct {
  char name[PERSIST_NAME_MAX + 1];
  const char *cwd;         // cwd:<path>, NULL when absent
  const char *agent;       // "claude" / "codex", NULL for the default command
  const char *agent_args;  // what followed `<agent>:`, may be ""
  bool restart;
  bool noreap;
  int idle;      // idle:<spec> in seconds, -1 when absent
  int first_arg; // without --session-router: first URL arg for the command
} route_t;

// 3d, 12h, 90m, 45s or plain seconds. -1 when unparseable.
static int parse_idle(const char *str) {
  char *end;
  long val = strtol(str, &end, 10);
  if (end == str || val < 0) return -1;
  long mult = 1;
  switch (*end) {
    case 'd':
      mult = 86400;
      end++;
      break;
    case 'h':
      mult = 3600;
      end++;
      break;
    case 'm':
      mult = 60;
      end++;
      break;
    case 's':
      end++;
      break;
    default:
      break;
  }
  if (*end != '\0' || val > 0x7fffffff / mult) return -1;
  return (int)(val * mult);
}

// Keep [A-Za-z0-9._-], drop the rest, cut at 64 — `tr -cd | cut -c1-64`.
static void sanitize_name(const char *in, char *out) {
  size_t n = 0;
  for (; in != NULL && *in != '\0' && n < PERSIST_NAME_MAX; in++) {
    char c = *in;
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
        c == '-')
      out[n++] = c;
  }
  out[n] = '\0';
  if (n == 0) snprintf(out, PERSIST_NAME_MAX + 1, "%s", "main");
}

static void route_parse(struct pss_tty *pss, route_t *rt) {
  memset(rt, 0, sizeof(*rt));
  rt->idle = -1;
  int i = 0;

  if (!server->session_router) {
    // One shared session. A leading `restart` (the UI's restart button) is
    // still honoured; every other URL arg goes to the command, as upstream.
    while (i < pss->argc && strcmp(pss->args[i], "restart") == 0) {
      rt->restart = true;
      i++;
    }
    rt->first_arg = i;
    sanitize_name(NULL, rt->name);
    return;
  }

  const char *name = NULL;
  bool name_explicit = false;
  for (; i < pss->argc; i++) {
    const char *a = pss->args[i];
    if (strncmp(a, "name:", 5) == 0) {
      name = a + 5;
      name_explicit = true;
    } else if (strncmp(a, "idle:", 5) == 0) {
      rt->idle = parse_idle(a + 5);
      if (rt->idle < 0) lwsl_warn("ignoring invalid idle: %s\n", a + 5);
    } else if (strcmp(a, "noreap") == 0) {
      rt->noreap = true;
    } else if (strcmp(a, "restart") == 0) {
      rt->restart = true;
    } else if (strncmp(a, "cwd:", 4) == 0) {
      rt->cwd = a[4] != '\0' ? a + 4 : NULL;
    } else if (strcmp(a, "claude") == 0 || strcmp(a, "codex") == 0) {
      rt->agent = a[1] == 'l' ? "claude" : "codex";
      rt->agent_args = "";
    } else if (strncmp(a, "claude:", 7) == 0) {
      rt->agent = "claude";
      rt->agent_args = a + 7;
    } else if (strncmp(a, "codex:", 6) == 0) {
      rt->agent = "codex";
      rt->agent_args = a + 6;
    } else {
      break;
    }
  }

  // Session spec: `<name>`, `tmux <name>` or `screen <name>`. There is only one
  // kind of session here, so the type keyword just introduces the name.
  if (i < pss->argc) {
    const char *spec = pss->args[i];
    if (strcmp(spec, "tmux") == 0 || strcmp(spec, "screen") == 0) {
      if (!name_explicit && i + 1 < pss->argc) name = pss->args[i + 1];
    } else if (!name_explicit) {
      name = spec;
    }
  }
  sanitize_name(name, rt->name);
}

// Split agent args like ttyd-session.sh's `xargs -n1`: whitespace separates,
// '…' and "…" keep it, a backslash outside quotes takes the next character
// literally. Empty tokens are dropped.
static char **split_args(const char *str, int *count) {
  char **out = NULL;
  int n = 0;
  char *tok = xmalloc(strlen(str) + 1);
  const char *p = str;

  while (*p != '\0') {
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    if (*p == '\0') break;
    size_t t = 0;
    char quote = 0;
    for (; *p != '\0'; p++) {
      if (quote) {
        if (*p == quote)
          quote = 0;
        else
          tok[t++] = *p;
      } else if (*p == '\'' || *p == '"') {
        quote = *p;
      } else if (*p == '\\' && p[1] != '\0') {
        tok[t++] = *++p;
      } else if (*p == ' ' || *p == '\t' || *p == '\n') {
        break;
      } else {
        tok[t++] = *p;
      }
    }
    if (t == 0) continue;
    tok[t] = '\0';
    out = xrealloc(out, (n + 1) * sizeof(char *));
    out[n++] = strdup(tok);
  }

  free(tok);
  *count = n;
  return out;
}

static char *home_dir(void) {
  char buf[1024];
  size_t len = sizeof(buf);
  if (uv_os_homedir(buf, &len) != 0) return NULL;
  return strdup(buf);
}

static char *env_dup(const char *name) {
  char small[1];
  size_t len = sizeof(small);
  if (uv_os_getenv(name, small, &len) != UV_ENOBUFS) return NULL;
  char *value = xmalloc(len);
  if (uv_os_getenv(name, value, &len) != 0) {
    free(value);
    return NULL;
  }
  return value;
}

static bool stat_path(const char *path, uv_stat_t *st) {
  uv_fs_t req;
  int err = uv_fs_stat(server->loop, &req, path, NULL);
  if (err == 0) *st = req.statbuf;
  uv_fs_req_cleanup(&req);
  return err == 0;
}

static bool is_dir(const char *path) {
  uv_stat_t st;
  return stat_path(path, &st) && S_ISDIR(st.st_mode);
}

static bool is_program(const char *path) {
  uv_stat_t st;
  if (!stat_path(path, &st) || S_ISDIR(st.st_mode)) return false;
#ifdef _WIN32
  return true;
#else
  return access(path, X_OK) == 0;
#endif
}

#ifdef _WIN32
#define PATH_LIST_SEP ';'
#define DIR_SEP "\\"
// .exe/.com only. A .cmd/.bat shim (the npm installs) would be run through
// cmd.exe, which re-parses the arguments with its own metacharacters — not
// something to feed URL input to.
static const char *program_exts[] = {".exe", ".com", NULL};
#else
#define PATH_LIST_SEP ':'
#define DIR_SEP "/"
static const char *program_exts[] = {"", NULL};
#endif

static char *find_in_dir(const char *dir, size_t dir_len, const char *name) {
  if (dir_len == 0) return NULL;
  for (const char **ext = program_exts; *ext != NULL; ext++) {
    size_t len = dir_len + strlen(DIR_SEP) + strlen(name) + strlen(*ext) + 1;
    char *path = xmalloc(len);
    snprintf(path, len, "%.*s%s%s%s", (int)dir_len, dir, DIR_SEP, name, *ext);
    if (is_program(path)) return path;
    free(path);
  }
  return NULL;
}

// The agent CLIs install themselves into ~/.local/bin, which a service's PATH
// rarely has — ttyd-session.sh prepends it for the same reason. Resolved here
// rather than left to execvp/CreateProcess so a missing CLI can fall back to
// the default command with a notice, and so Windows never searches the
// current directory for it.
static char *find_program(const char *name) {
  char *found = NULL;
  char *home = home_dir();
  if (home != NULL) {
    size_t len = strlen(home) + sizeof(DIR_SEP ".local" DIR_SEP "bin");
    char *dir = xmalloc(len);
    snprintf(dir, len, "%s%s.local%sbin", home, DIR_SEP, DIR_SEP);
    found = find_in_dir(dir, strlen(dir), name);
    free(dir);
    free(home);
  }

  char *path = found == NULL ? env_dup("PATH") : NULL;
  for (char *p = path; p != NULL && found == NULL;) {
    char *sep = strchr(p, PATH_LIST_SEP);
    size_t len = sep != NULL ? (size_t)(sep - p) : strlen(p);
    found = find_in_dir(p, len, name);
    p = sep != NULL ? sep + 1 : NULL;
  }
  free(path);
  return found;
}

// `~` and `~/…` (or `~\…`) against the home directory; anything else as is.
static char *expand_home(const char *path) {
  if (path[0] != '~' || (path[1] != '\0' && path[1] != '/' && path[1] != '\\')) return strdup(path);
  char *home = home_dir();
  if (home == NULL) return strdup(path);
  size_t len = strlen(home) + strlen(path);
  char *out = xmalloc(len);
  snprintf(out, len, "%s%s", home, path + 1);
  free(home);
  return out;
}

// A copy of `str` safe to print into the terminal: control characters, DEL
// and C1 controls (U+0080..U+009F as UTF-8) become `?`, so a URL arg cannot
// carry escape sequences into the session it names.
static char *printable(const char *str) {
  size_t len = strlen(str);
  char *out = xmalloc(len + 1);
  size_t n = 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)str[i];
    if (c < 0x20 || c == 0x7f) {
      out[n++] = '?';
    } else if (c == 0xc2 && i + 1 < len && (unsigned char)str[i + 1] >= 0x80 && (unsigned char)str[i + 1] <= 0x9f) {
      out[n++] = '?';
      i++;
    } else {
      out[n++] = (char)c;
    }
  }
  out[n] = '\0';
  return out;
}

static void session_notice(persist_session *s, const char *fmt, const char *a, const char *b) {
  char line[1024];
  int n = snprintf(line, sizeof(line), "\x1b[33mttyd: ");
  n += snprintf(line + n, sizeof(line) - n, fmt, a, b);
  if (n > (int)sizeof(line) - 8) n = (int)sizeof(line) - 8;
  n += snprintf(line + n, sizeof(line) - n, "\x1b[0m\r\n");
  session_output(s, line, (size_t)n);
}

static char **copy_argv(char **src, int count, char **extra, int extra_count) {
  char **argv = xmalloc((count + extra_count + 1) * sizeof(char *));
  int n = 0;
  for (int i = 0; i < count; i++) argv[n++] = strdup(src[i]);
  for (int i = 0; i < extra_count; i++) argv[n++] = strdup(extra[i]);
  argv[n] = NULL;
  return argv;
}

static persist_session *session_create(struct pss_tty *pss, route_t *rt, uint16_t columns, uint16_t rows) {
  persist_session *s = xmalloc(sizeof(persist_session));
  memset(s, 0, sizeof(persist_session));
  snprintf(s->name, sizeof(s->name), "%s", rt->name);
  snprintf(s->user, sizeof(s->user), "%s", pss->user);
  s->idle = rt->idle;
  s->noreap = rt->noreap;
  s->columns = columns;
  s->rows = rows;
  s->ring.cap = server->persist_buffer;
  s->ring.data = xmalloc(s->ring.cap);
  modes_reset(&s->start_modes);
  modes_reset(&s->live_modes);
  s->created_at = s->last_activity = now_ms();
  uv_timer_init(server->loop, &s->timer);
  uv_timer_init(server->loop, &s->aux);
  s->timer.data = s->aux.data = s;
  s->open_handles = 2;

  // Working directory: the route's, if it names a directory; else where the
  // command would have started anyway.
  if (rt->cwd != NULL) {
    char *dir = expand_home(rt->cwd);
    if (is_dir(dir)) {
      s->cwd = dir;
    } else {
      free(dir);
      s->cwd = home_dir();
      char *shown = printable(rt->cwd);
      session_notice(s, "cwd '%s' is not a directory, starting in %s", shown, s->cwd != NULL ? s->cwd : "?");
      free(shown);
    }
  } else if (server->cwd != NULL) {
    s->cwd = strdup(server->cwd);
  }

  if (rt->agent != NULL) {
    char *program = find_program(rt->agent);
    if (program != NULL) {
      int argc = 0;
      char **args = split_args(rt->agent_args, &argc);
      s->argv = xmalloc((argc + 2) * sizeof(char *));
      s->argv[0] = program;
      for (int i = 0; i < argc; i++) s->argv[i + 1] = args[i];
      s->argv[argc + 1] = NULL;
      free(args);
      s->agent = true;
    } else {
      session_notice(s, "%s CLI not found, starting %s", rt->agent, server->command);
    }
  }
  if (s->argv == NULL) {
    int extra = server->session_router ? 0 : pss->argc - rt->first_arg;
    s->argv = copy_argv(server->argv, server->argc, pss->args + rt->first_arg, extra);
  }

  s->next = sessions;
  sessions = s;
  if (!session_spawn(s)) {
    session_free(s);
    return NULL;
  }
  return s;
}

// ---------------------------------------------------------------------------
// Clients

bool persist_attach(struct pss_tty *pss, uint16_t columns, uint16_t rows) {
  route_t rt;
  route_parse(pss, &rt);

  persist_session *s = session_find(rt.name);
  if (s != NULL && rt.restart) {
    lwsl_notice("session %s: restart requested by %s\n", s->name, pss->address);
    session_kill(s, LWS_CLOSE_STATUS_GOINGAWAY);
    s = NULL;
  }
  if (s == NULL) {
    s = session_create(pss, &rt, columns, rows);
    if (s == NULL) return false;
  } else {
    // idle:/noreap are sticky: a later bare `name:x` keeps what was set.
    if (rt.idle >= 0) s->idle = rt.idle;
    if (rt.noreap) s->noreap = true;
  }
  uv_timer_stop(&s->timer);

  pss->session = s;
  pss->session_next = s->clients;
  s->clients = pss;
  s->client_count++;
  pss->columns = columns;
  pss->rows = rows;
  pss->last_active = uv_now(server->loop);
  pss->paused = false;
  mode_tracker unused;
  pss->sent = replay_origin(s, &unused);
  pss->resync = true;
  s->last_activity = now_ms();

  // Attaching counts as a resize: the newcomer's size wins. When it changes
  // nothing, a program on the alternate screen still has to repaint what the
  // replay cannot reproduce.
  if (columns > 0 && rows > 0) {
    s->size_owner = pss;
    if (columns != s->columns || rows != s->rows)
      session_resize(s, columns, rows);
    else if (s->live_modes.modes & MODES_ALT_SCREEN)
      session_nudge(s);
  }

  lwsl_notice("WS attached to session %s, session clients: %d\n", s->name, s->client_count);
  lws_callback_on_writable(pss->wsi);
  session_flow(s);
  return true;
}

void persist_detach(struct pss_tty *pss) {
  persist_session *s = pss->session;
  if (s == NULL) return;

  for (struct pss_tty **p = &s->clients; *p != NULL; p = &(*p)->session_next) {
    if (*p == pss) {
      *p = pss->session_next;
      break;
    }
  }
  pss->session = NULL;
  pss->session_next = NULL;
  s->client_count--;
  s->last_activity = now_ms();

  // The size follows whoever was active most recently.
  if (s->size_owner == pss) {
    s->size_owner = NULL;
    for (struct pss_tty *c = s->clients; c != NULL; c = c->session_next) {
      if (c->columns > 0 && (s->size_owner == NULL || c->last_active > s->size_owner->last_active)) s->size_owner = c;
    }
    if (s->size_owner != NULL) session_resize(s, s->size_owner->columns, s->size_owner->rows);
  }

  lwsl_notice("WS detached from session %s, session clients: %d\n", s->name, s->client_count);
  if (s->client_count == 0) {
    if (s->process == NULL) {
      session_free(s);
      return;
    }
    if (!force_exit) idle_arm(s);
  }
  session_flow(s);
}

int persist_writable(struct pss_tty *pss) {
  static unsigned char out[LWS_PRE + 1 + PREFIX_MAX + CHUNK_MAX];
  persist_session *s = pss->session;
  if (s == NULL) return 0;
  // A paused client waits for new output — but a dead session has none coming:
  // the rest of its ring is flushed and the socket closed whatever the pause,
  // or the session and its buffer stay allocated until the client resumes.
  if (pss->paused && !s->dead) return 0;

  ring_t *r = &s->ring;
  unsigned char *msg = out + LWS_PRE;
  size_t n = 0;
  msg[n++] = OUTPUT;

  // A new client, or one the ring has overtaken: start over from a clean
  // terminal at the oldest safe point.
  if (pss->resync || pss->sent < r->tail) {
    mode_tracker modes;
    pss->sent = replay_origin(s, &modes);
    n += modes_prefix(&modes, (char *)msg + n, PREFIX_MAX);
    pss->resync = false;
  }

  if (pss->sent < r->head) {
    size_t off = (size_t)(pss->sent % r->cap);
    size_t len = r->cap - off;
    if (len > r->head - pss->sent) len = (size_t)(r->head - pss->sent);
    if (len > CHUNK_MAX) len = CHUNK_MAX;
    memcpy(msg + n, r->data + off, len);
    n += len;
    pss->sent += len;
  }

  if (n > 1) {
    if (lws_write(pss->wsi, msg, n, LWS_WRITE_BINARY) < (int)n) {
      lwsl_err("write OUTPUT to WS\n");
      return -1;
    }
    if (pss->sent < r->head || s->dead) lws_callback_on_writable(pss->wsi);
    session_flow(s);
    return 0;
  }

  if (s->dead) {
    lws_close_reason(pss->wsi, s->close_status, NULL, 0);
    return 1;
  }
  return 0;
}

void persist_input(struct pss_tty *pss, const char *data, size_t len) {
  persist_session *s = pss->session;
  if (s == NULL || s->process == NULL) return;

  pss->last_active = uv_now(server->loop);
  s->last_activity = now_ms();
  if (s->size_owner != pss && pss->columns > 0) {
    s->size_owner = pss;
    session_resize(s, pss->columns, pss->rows);
  }

  int err = pty_write(s->process, pty_buf_init((char *)data, len));
  if (err) lwsl_warn("session %s: uv_write: %s (%s)\n", s->name, uv_err_name(err), uv_strerror(err));
}

void persist_resize(struct pss_tty *pss, uint16_t columns, uint16_t rows) {
  if (columns == 0 || rows == 0) return;
  pss->columns = columns;
  pss->rows = rows;
  pss->last_active = uv_now(server->loop);
  persist_session *s = pss->session;
  if (s == NULL) return;
  s->size_owner = pss;
  session_resize(s, columns, rows);
}

void persist_pause(struct pss_tty *pss, bool paused) {
  pss->paused = paused;
  persist_session *s = pss->session;
  if (s == NULL) return;
  if (!paused) lws_callback_on_writable(pss->wsi);
  session_flow(s);
}

const char *persist_session_name(struct pss_tty *pss) { return pss->session != NULL ? pss->session->name : NULL; }

char *persist_list_json(void) {
  json_object *list = json_object_new_array();
  for (persist_session *s = sessions; s != NULL; s = s->next) {
    json_object *o = json_object_new_object();
    json_object_object_add(o, "name", json_object_new_string(s->name));
    json_object_object_add(o, "cwd", s->cwd != NULL ? json_object_new_string(s->cwd) : NULL);
    json_object_object_add(o, "command", json_object_new_string(s->argv[0]));
    json_object_object_add(o, "clients", json_object_new_int(s->client_count));
    json_object_object_add(o, "pid", json_object_new_int(s->pid));
    json_object_object_add(o, "createdAt", json_object_new_int64(s->created_at));
    json_object_object_add(o, "lastActivity", json_object_new_int64(s->last_activity));
    json_object_array_add(list, o);
  }
  char *out = strdup(json_object_to_json_string_ext(list, JSON_C_TO_STRING_PLAIN));
  json_object_put(list);
  return out;
}

int persist_kill_all(void) {
  while (sessions != NULL) {
    persist_session *s = sessions;
    session_kill(s, LWS_CLOSE_STATUS_GOINGAWAY);
  }
  return live_processes;
}
