/* The library: starts cefoff-host and talks to it. See include/cefoff.h. */
#define _GNU_SOURCE
#include "cefoff.h"
#include "wire.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

typedef struct page {
  struct page *next;
  uint32_t id;
  int buffer, width, height;    /* the mapped frame */
  uint8_t *pixels; size_t bytes;
  int have, held, resized, nrects;
  cefoff_rect rects[CEFOFF_MAX_RECTS];
  audio_ring *audio;
  cefoff_gpu_frame_info gpu; int gpu_got, gpu_have; /* images arrived of this set; a picture waits */
  int gpu_lost, gpu_told;      /* an image did not arrive (out of file descriptors?): no pictures any more */
} page;

struct cefoff {
  pid_t pid;
  int sock, gone, told, reaped;
  char why[256];
  uint32_t next_id;
  page *pages;
  uint8_t *in; size_t in_len, in_cap, in_pos;
  uint8_t *out; size_t out_len, out_cap, out_pos;
  int fds[32], nfds;
  char *text;                  /* the last event's */
};

static _Thread_local char g_error[512];
static int fail(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt); vsnprintf(g_error, sizeof g_error, fmt, ap); va_end(ap);
  return -1;
}
const char *cefoff_error(void) { return g_error; }
int cefoff_version(void) { return CEFOFF_VERSION; }
int cefoff_host_pid(cefoff *c) { return c ? (int)c->pid : 0; }

static void gone(cefoff *c, const char *why) {
  if (c->gone) return;
  c->gone = 1;
  int status;
  /* the exit code says more than "connection closed"; it may take a moment to arrive */
  for (int i = 0; i < 20 && !c->reaped; i++) {
    if (waitpid(c->pid, &status, WNOHANG) == c->pid) { c->reaped = 1; break; }
    nanosleep(&(struct timespec){0, 1000000}, NULL);
  }
  if (!c->reaped) snprintf(c->why, sizeof c->why, "%s", why);
  else if (WIFSIGNALED(status)) snprintf(c->why, sizeof c->why, "cefoff-host was ended by signal %d", WTERMSIG(status));
  else if (WEXITSTATUS(status) == 127) snprintf(c->why, sizeof c->why, "cefoff-host did not start (a library is missing?)");
  else if (WEXITSTATUS(status) == 3) snprintf(c->why, sizeof c->why, "no sandbox: this system allows no unprivileged user namespaces");
  else if (WEXITSTATUS(status) == 4) snprintf(c->why, sizeof c->why, "the profile folder is in use or cannot be written");
  else if (WEXITSTATUS(status) == 5) snprintf(c->why, sizeof c->why, "cefoff-host is of another version than the library");
  else snprintf(c->why, sizeof c->why, "cefoff-host ended with code %d", WEXITSTATUS(status));
}

static int grow(uint8_t **buf, size_t *cap, size_t need) {
  if (need <= *cap) return 1;
  size_t n = *cap ? *cap : 65536;
  while (n < need) n *= 2;
  uint8_t *p = realloc(*buf, n);
  if (!p) return 0;
  *buf = p; *cap = n;
  return 1;
}

static void flush(cefoff *c) {
  while (!c->gone && c->out_pos < c->out_len) {
    ssize_t n = send(c->sock, c->out + c->out_pos, c->out_len - c->out_pos, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n > 0) c->out_pos += (size_t)n;
    else if (n < 0 && errno == EINTR) continue;
    else {
      if (n < 0 && errno != EAGAIN) gone(c, strerror(errno));
      break;
    }
  }
  if (c->out_pos == c->out_len) c->out_pos = c->out_len = 0;
}

static void post(cefoff *c, wire_msg m, const char *text) {
  if (!c || c->gone) return;
  m.len = text ? (uint32_t)strnlen(text, WIRE_MAX) : 0;
  if (c->out_pos) { memmove(c->out, c->out + c->out_pos, c->out_len - c->out_pos); c->out_len -= c->out_pos; c->out_pos = 0; }
  if (c->out_len > WIRE_MAX * 2u) return; /* the host hangs: don't collect for ever */
  if (!grow(&c->out, &c->out_cap, c->out_len + sizeof m + m.len)) return;
  memcpy(c->out + c->out_len, &m, sizeof m);
  if (m.len) memcpy(c->out + c->out_len + sizeof m, text, m.len);
  c->out_len += sizeof m + m.len;
  flush(c);
}

static page *find(cefoff *c, uint32_t id) {
  if (c) for (page *p = c->pages; p; p = p->next) if (p->id == id) return p;
  return NULL;
}
static void close_images(page *p) {
  for (int i = 0; i < p->gpu_got; i++) if (p->gpu.fds[i] >= 0) close(p->gpu.fds[i]);
  p->gpu_got = p->gpu_have = 0;
}
static void unmap(page *p) {
  if (p->pixels) munmap(p->pixels, p->bytes);
  p->pixels = NULL; p->bytes = 0; p->have = p->held = 0;
}
static void drop(cefoff *c, uint32_t id) {
  for (page **pp = &c->pages; *pp; pp = &(*pp)->next) if ((*pp)->id == id) {
    page *p = *pp;
    *pp = p->next;
    unmap(p);
    if (p->gpu.new_set) close_images(p);
    if (p->audio) munmap(p->audio, sizeof *p->audio);
    free(p);
    return;
  }
}

/* map memory the host made, after checking that it is that large and stays so (else reading it could kill us) */
static void *map(int fd, size_t bytes, int prot) {
  struct stat st;
  int seals = fcntl(fd, F_GET_SEALS);
  if (seals < 0 || !(seals & F_SEAL_SHRINK) || fstat(fd, &st) || (size_t)st.st_size < bytes) return NULL;
  void *p = mmap(NULL, bytes, prot, MAP_SHARED, fd, 0);
  return p == MAP_FAILED ? NULL : p;
}

static int take_fd(cefoff *c) {
  if (!c->nfds) return -1;
  int fd = c->fds[0];
  memmove(c->fds, c->fds + 1, sizeof(int) * (size_t)--c->nfds);
  return fd;
}

static void on_frame(cefoff *c, const wire_msg *m, const cefoff_rect *rects, int n) {
  page *p = find(c, m->page);
  int fd = m->d ? take_fd(c) : -1;
  if (p && m->b > 0 && m->c > 0 && m->b <= 16384 && m->c <= 16384) {
    if (m->d) {
      unmap(p);
      p->bytes = (size_t)m->b * (size_t)m->c * 4;
      p->pixels = fd >= 0 ? map(fd, p->bytes, PROT_READ) : NULL;
      p->buffer = m->a; p->width = m->b; p->height = m->c;
      p->resized = 1;
    }
    if (p->pixels && p->buffer == m->a) {
      p->have = 1; p->nrects = 0;
      if (p->resized) { p->nrects = 1; p->rects[0] = (cefoff_rect){0, 0, p->width, p->height}; }
      else for (int i = 0; i < n && p->nrects < CEFOFF_MAX_RECTS; i++) {
        cefoff_rect r = rects[i];
        if (r.x >= 0 && r.y >= 0 && r.w > 0 && r.h > 0 && r.w <= p->width - r.x && r.h <= p->height - r.y) p->rects[p->nrects++] = r;
      }
    }
  }
  if (fd >= 0) close(fd);
}

static void on_gpu(cefoff *c, const wire_msg *m, const uint8_t *data) {
  page *p = find(c, m->page);
  if (m->type == W_GPU_FRAME) {
    if (!p || p->gpu.set != m->a || p->gpu_got != CEFOFF_GPU_IMAGES || m->b < 0 || m->b >= CEFOFF_GPU_IMAGES) return;
    if (p->gpu_have) cefoff_gpu_free(c, p->id, p->gpu.set, p->gpu.image); /* nobody took it: the newer one counts */
    p->gpu.image = m->b;
    p->gpu_have = 1;
    return;
  }
  int fd = take_fd(c);
  if (p && fd >= 0 && !p->gpu_lost && m->len == sizeof p->gpu.bytes && m->b >= 0 && m->b < CEFOFF_GPU_IMAGES) {
    if (m->b == 0) {
      if (p->gpu.new_set) close_images(p); /* the last set was never taken */
      p->gpu = (cefoff_gpu_frame_info){.set = m->a, .width = m->c, .height = m->d, .mipmaps = m->e, .new_set = 1};
      memcpy(&p->gpu.bytes, data, sizeof p->gpu.bytes);
      p->gpu_got = p->gpu_have = 0;
    }
    if (p->gpu.set == m->a && p->gpu_got == m->b) { p->gpu.fds[p->gpu_got++] = fd; return; }
  }
  if (fd >= 0) close(fd);
  if (p && !p->gpu_lost) { p->gpu_lost = 1; if (p->gpu.new_set) close_images(p); p->gpu.new_set = p->gpu_got = p->gpu_have = 0; }
}

/* read what is there; 0 when nothing (more) came */
static int receive(cefoff *c) {
  if (c->gone) return 0;
  if (c->in_pos) { memmove(c->in, c->in + c->in_pos, c->in_len - c->in_pos); c->in_len -= c->in_pos; c->in_pos = 0; }
  if (!grow(&c->in, &c->in_cap, c->in_len + 65536)) return 0;
  union { char buf[CMSG_SPACE(sizeof(int) * 8)]; struct cmsghdr align; } ctl;
  struct iovec iov = {c->in + c->in_len, c->in_cap - c->in_len};
  struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl.buf, .msg_controllen = sizeof ctl.buf};
  ssize_t n;
  do n = recvmsg(c->sock, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC); while (n < 0 && errno == EINTR);
  if (n < 0) { if (errno != EAGAIN) gone(c, strerror(errno)); return 0; }
  for (struct cmsghdr *h = CMSG_FIRSTHDR(&mh); h; h = CMSG_NXTHDR(&mh, h))
    if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) {
      int count = (int)((h->cmsg_len - CMSG_LEN(0)) / sizeof(int)), fd;
      for (int i = 0; i < count; i++) {
        memcpy(&fd, CMSG_DATA(h) + sizeof(int) * (size_t)i, sizeof fd);
        if (c->nfds < 32) c->fds[c->nfds++] = fd; else close(fd);
      }
    }
  if (n == 0) { gone(c, "cefoff-host closed the connection"); return 0; }
  c->in_len += (size_t)n;
  return 1;
}

int cefoff_poll(cefoff *c, cefoff_event *e) {
  if (!c || !e) return 0;
  flush(c);
  int budget = 64; /* a chatty page must not hold the frame up */
  for (;;) {
    size_t left = c->in_len - c->in_pos;
    wire_msg m;
    if (left >= sizeof m) {
      memcpy(&m, c->in + c->in_pos, sizeof m);
      if (m.len > WIRE_MAX) { gone(c, "bad data from cefoff-host"); c->in_len = c->in_pos = 0; continue; }
      if (left >= sizeof m + m.len) {
        const uint8_t *data = c->in + c->in_pos + sizeof m;
        c->in_pos += sizeof m + m.len;
        if (m.type == W_FRAME) {
          cefoff_rect r[CEFOFF_MAX_RECTS];
          int n = (int)(m.len / sizeof *r);
          if (n > CEFOFF_MAX_RECTS) n = CEFOFF_MAX_RECTS;
          memcpy(r, data, sizeof *r * (size_t)n);
          on_frame(c, &m, r, n);
          continue;
        }
        if (m.type == W_GPU_IMAGE || m.type == W_GPU_FRAME) { on_gpu(c, &m, data); continue; }
        if (m.type == W_AUDIO) {
          page *p = find(c, m.page);
          int fd = take_fd(c);
          if (p && !p->audio && fd >= 0) p->audio = map(fd, sizeof(audio_ring), PROT_READ | PROT_WRITE);
          if (fd >= 0) close(fd);
          continue;
        }
        if (m.type != CEFOFF_READY && !find(c, m.page)) continue; /* closed here already */
        free(c->text);
        c->text = malloc(m.len + 1u);
        if (c->text) { memcpy(c->text, data, m.len); c->text[m.len] = 0; }
        *e = (cefoff_event){(int32_t)m.type, m.page, m.a, m.b, c->text ? c->text : ""};
        if (m.type == CEFOFF_CLOSED) drop(c, m.page);
        return 1;
      }
    }
    if (budget-- <= 0 || !receive(c)) break;
  }
  if (!c->gone) for (page *p = c->pages; p; p = p->next) if (p->gpu_lost && !p->gpu_told) {
    p->gpu_told = 1;
    *e = (cefoff_event){CEFOFF_GPU_FAILED, p->id, 0, 0, "an image did not arrive (too many open files?)"};
    return 1;
  }
  if (c->gone && !c->told) {
    c->told = 1;
    while (c->pages) drop(c, c->pages->id);
    *e = (cefoff_event){CEFOFF_HOST_GONE, 0, 0, 0, c->why};
    return 1;
  }
  return 0;
}

int cefoff_frame(cefoff *c, uint32_t id, cefoff_frame_info *f) {
  page *p = find(c, id);
  if (!p || !f || !p->have || p->held) return 0;
  p->held = 1;
  f->pixels = p->pixels; f->width = p->width; f->height = p->height; f->stride = p->width * 4;
  f->resized = p->resized; f->rect_count = p->nrects;
  memcpy(f->rects, p->rects, sizeof f->rects);
  return 1;
}
void cefoff_frame_done(cefoff *c, uint32_t id) {
  page *p = find(c, id);
  if (!p || !p->held) return;
  p->have = p->held = p->resized = 0;
  post(c, (wire_msg){.type = W_ACK, .page = id, .a = p->buffer}, NULL);
}

int cefoff_gpu_frame(cefoff *c, uint32_t id, cefoff_gpu_frame_info *f) {
  page *p = find(c, id);
  if (!p || !f || !p->gpu_have) return 0;
  *f = p->gpu;
  p->gpu_have = p->gpu.new_set = 0;
  return 1;
}
void cefoff_gpu_free(cefoff *c, uint32_t id, int set, int image) {
  if (find(c, id)) post(c, (wire_msg){.type = W_GPU_FREE, .page = id, .a = set, .b = image}, NULL);
}

int cefoff_audio(cefoff *c, uint32_t id, float *out, int max) {
  page *p = find(c, id);
  if (!p || !p->audio || max <= 0) return 0;
  audio_ring *r = p->audio;
  uint64_t w = __atomic_load_n(&r->written, __ATOMIC_ACQUIRE), pos = r->read, n = w - pos;
  if (n > AUDIO_FRAMES) { pos = w; n = 0; }
  if (n > AUDIO_RATE / 4) { pos = w - AUDIO_RATE / 10; n = AUDIO_RATE / 10; }
  if (n > (uint64_t)max) n = (uint64_t)max;
  for (uint64_t i = 0; i < n; i++) {
    uint64_t k = ((pos + i) & (AUDIO_FRAMES - 1)) * 2;
    out[i * 2] = r->samples[k]; out[i * 2 + 1] = r->samples[k + 1];
  }
  __atomic_store_n(&r->read, pos + n, __ATOMIC_RELEASE);
  return (int)n;
}

/* ---- pages ---- */
static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

uint32_t cefoff_open(cefoff *c, const cefoff_page_config *g) {
  if (!c || !g || g->size < sizeof *g) { fail("bad page configuration"); return 0; }
  if (c->gone) { fail("the browser is gone: %s", c->why); return 0; }
  if (g->width < 1 || g->height < 1 || g->width > 8192 || g->height > 8192) { fail("bad page size"); return 0; }
  const char *url = g->url && *g->url ? g->url : "about:blank";
  char *with_gpu = NULL;
  if (g->flags & CEFOFF_PAGE_GPU) {
    if (!g->gpu || strlen(g->gpu) != 64) { fail("CEFOFF_PAGE_GPU needs the device's identifiers in gpu"); return 0; }
    if (asprintf(&with_gpu, "%s%s", g->gpu, url) < 0) { fail("out of memory"); return 0; }
    url = with_gpu;
  }
  page *p = calloc(1, sizeof *p);
  if (!p) { free(with_gpu); fail("out of memory"); return 0; }
  p->id = ++c->next_id;
  p->next = c->pages; c->pages = p;
  post(c, (wire_msg){.type = W_OPEN, .page = p->id, .a = g->width, .b = g->height, .c = g->fps ? clamp(g->fps, 1, 60) : 30,
    .d = (int32_t)g->flags, .e = (int32_t)(g->background ? g->background : 0xffffffffu)}, url);
  free(with_gpu);
  return p->id;
}
#define SEND(id, text, ...) do { if (find(c, id)) post(c, (wire_msg){.page = id, __VA_ARGS__}, text); } while (0)
void cefoff_close(cefoff *c, uint32_t id) {
  page *p = find(c, id);
  if (p) { unmap(p); post(c, (wire_msg){.type = W_CLOSE, .page = id}, NULL); }
}
void cefoff_load(cefoff *c, uint32_t id, const char *url) { if (url) SEND(id, url, .type = W_LOAD); }
void cefoff_resize(cefoff *c, uint32_t id, int w, int h) { SEND(id, NULL, .type = W_RESIZE, .a = clamp(w, 1, 8192), .b = clamp(h, 1, 8192)); }
void cefoff_set_fps(cefoff *c, uint32_t id, int fps) { SEND(id, NULL, .type = W_FPS, .a = clamp(fps, 1, 60)); }
void cefoff_hide(cefoff *c, uint32_t id, int hidden) { SEND(id, NULL, .type = W_HIDE, .a = hidden != 0); }
void cefoff_back(cefoff *c, uint32_t id) { SEND(id, NULL, .type = W_NAV, .a = 0); }
void cefoff_forward(cefoff *c, uint32_t id) { SEND(id, NULL, .type = W_NAV, .a = 1); }
void cefoff_reload(cefoff *c, uint32_t id) { SEND(id, NULL, .type = W_NAV, .a = 2); }
void cefoff_stop_load(cefoff *c, uint32_t id) { SEND(id, NULL, .type = W_NAV, .a = 3); }
void cefoff_zoom(cefoff *c, uint32_t id, double f) { SEND(id, NULL, .type = W_ZOOM, .a = (int32_t)((f < 0.25 ? 0.25 : f > 5 ? 5 : f) * 1000)); }
void cefoff_js(cefoff *c, uint32_t id, const char *code) { if (code) SEND(id, code, .type = W_JS); }
void cefoff_focus(cefoff *c, uint32_t id, int on) { SEND(id, NULL, .type = W_FOCUS, .a = on != 0); }
void cefoff_mouse_move(cefoff *c, uint32_t id, int x, int y, int mods) { SEND(id, NULL, .type = W_MOVE, .a = x, .b = y, .c = mods); }
void cefoff_mouse_leave(cefoff *c, uint32_t id) { SEND(id, NULL, .type = W_MOVE, .a = -1, .b = -1, .d = 1); }
void cefoff_mouse_button(cefoff *c, uint32_t id, int x, int y, int button, int down, int clicks, int mods) {
  SEND(id, NULL, .type = W_BUTTON, .a = x, .b = y, .c = clamp(button, 0, 2) | (down != 0) << 8 | clamp(clicks, 1, 3) << 16, .d = mods);
}
void cefoff_wheel(cefoff *c, uint32_t id, int x, int y, int dx, int dy, int mods) { SEND(id, NULL, .type = W_WHEEL, .a = x, .b = y, .c = dx, .d = dy, .e = mods); }
void cefoff_key(cefoff *c, uint32_t id, int key, int down, int mods) { SEND(id, NULL, .type = W_KEY, .a = key, .b = down != 0, .c = mods); }
void cefoff_text(cefoff *c, uint32_t id, const char *s) { if (s && *s) SEND(id, s, .type = W_TEXT); }

/* ---- start and stop ---- */
static char *fmt(const char *f, ...) {
  char *s = NULL; va_list ap; va_start(ap, f);
  if (vasprintf(&s, f, ap) < 0) s = NULL;
  va_end(ap);
  return s;
}

int cefoff_start(const cefoff_config *g, cefoff **out) {
  if (!out) return fail("no place for the result");
  *out = NULL;
  cefoff_config none = {.size = sizeof none};
  if (!g) g = &none;
  if (g->size < sizeof *g) return fail("bad configuration size");

  Dl_info self; char *here = NULL, *slash;
  if (dladdr((void *)cefoff_start, &self) && self.dli_fname) here = realpath(self.dli_fname, NULL);
  if (here && (slash = strrchr(here, '/'))) *slash = 0;
  char *host = g->host_path ? strdup(g->host_path) : fmt("%s/cefoff-host", here ? here : ".");
  char *cef = g->cef_dir ? realpath(g->cef_dir, NULL) : fmt("%s/cef", here ? here : ".");
  free(here);
  char *args[128] = {0}, *switches = NULL, **env = NULL, *probe = NULL, *envlib = NULL;
  int n = 0, sv[2] = {-1, -1}, result = -1, i = 0, err;
  cefoff *c = NULL;

  if (!host || access(host, X_OK)) { fail("cefoff-host not found: %s", host ? host : "?"); goto end; }
  if (!cef) { fail("CEF folder not found: %s", g->cef_dir ? g->cef_dir : "?"); goto end; }
  static const char *const needed[] = {"libcef.so", "icudtl.dat", "resources.pak", "locales"};
  for (size_t k = 0; k < sizeof needed / sizeof *needed; k++) {
    probe = fmt("%s/%s", cef, needed[k]);
    int missing = !probe || access(probe, R_OK);
    free(probe);
    if (missing) { fail("CEF is incomplete: no %s in %s", needed[k], cef); goto end; }
  }

  args[n++] = strdup(host);
  args[n++] = fmt("--cefoff-wire=%d", WIRE_VERSION);
  args[n++] = fmt("--cefoff-dir=%s", cef);
  if (g->profile_dir) args[n++] = fmt("--cefoff-profile=%s", g->profile_dir);
  if (g->locale) args[n++] = fmt("--lang=%s", g->locale);
  if (g->flags & CEFOFF_NO_SANDBOX) args[n++] = strdup("--no-sandbox");
  if (g->switches && (switches = strdup(g->switches))) {
    char *save = NULL;
    for (char *s = strtok_r(switches, "\n", &save); s && n < 120; s = strtok_r(NULL, "\n", &save)) args[n++] = strdup(s);
  }

  /* the environment as it is, but Chromium finds its libraries, and overlays (LD_PRELOAD) stay out of it */
  int count = 0;
  while (environ[count]) count++;
  env = calloc((size_t)count + 2, sizeof *env);
  if (!env) { fail("out of memory"); goto end; }
  for (int k = 0; k < count; k++)
    if (strncmp(environ[k], "LD_LIBRARY_PATH=", 16) && strncmp(environ[k], "LD_PRELOAD=", 11)) env[i++] = environ[k];
  const char *old = getenv("LD_LIBRARY_PATH");
  envlib = old && *old ? fmt("LD_LIBRARY_PATH=%s:%s", cef, old) : fmt("LD_LIBRARY_PATH=%s", cef);
  env[i++] = envlib;

  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv)) { fail("socketpair: %s", strerror(errno)); goto end; }
  /* dup2 onto itself would keep close-on-exec, so the child's end must not already be number 3 */
  if (sv[1] == WIRE_FD) { int moved = fcntl(sv[1], F_DUPFD_CLOEXEC, WIRE_FD + 1); close(sv[1]); sv[1] = moved; }
  c = calloc(1, sizeof *c);
  if (!c || sv[1] < 0) { fail("out of memory"); goto end; }

  posix_spawn_file_actions_t fa; posix_spawnattr_t at; sigset_t set;
  posix_spawn_file_actions_init(&fa); posix_spawnattr_init(&at);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&fa, sv[1], WIRE_FD);
  sigemptyset(&set); posix_spawnattr_setsigmask(&at, &set);
  sigfillset(&set); posix_spawnattr_setsigdefault(&at, &set);
  posix_spawnattr_setpgroup(&at, 0); /* a group of its own: Ctrl+C goes to the program, which then stops us */
  posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
  err = posix_spawn(&c->pid, host, &fa, &at, args, env);
  posix_spawn_file_actions_destroy(&fa); posix_spawnattr_destroy(&at);
  if (err) { fail("cannot run %s: %s", host, strerror(err)); goto end; }
  c->sock = sv[0]; sv[0] = -1;
  *out = c; c = NULL; result = 0;
end:
  if (sv[0] >= 0) close(sv[0]);
  if (sv[1] >= 0) close(sv[1]);
  for (int k = 0; k < n; k++) free(args[k]);
  free(host); free(cef); free(switches); free(env); free(envlib); free(c);
  return result;
}

void cefoff_quit(cefoff *c) { post(c, (wire_msg){.type = W_QUIT}, NULL); }

static int reap(cefoff *c, int ms) {
  for (int t = 0; !c->reaped; t += 5) {
    pid_t r = waitpid(c->pid, NULL, WNOHANG);
    if (r == c->pid || (r < 0 && errno == ECHILD)) { c->reaped = 1; break; }
    if (t >= ms) return 0;
    nanosleep(&(struct timespec){0, 5000000}, NULL);
  }
  return 1;
}

void cefoff_stop(cefoff *c) {
  if (!c) return;
  post(c, (wire_msg){.type = W_QUIT}, NULL);
  shutdown(c->sock, SHUT_WR); /* also says quit, if the message did not fit */
  /* keep reading, or the host could wait for us */
  for (int i = 0; i < 700 && !reap(c, 0); i++) {
    char junk[65536];
    ssize_t n = recv(c->sock, junk, sizeof junk, MSG_DONTWAIT);
    if (n <= 0) nanosleep(&(struct timespec){0, 5000000}, NULL);
  }
  if (!c->reaped) { kill(-c->pid, SIGKILL); reap(c, 500); }
  close(c->sock);
  while (c->pages) drop(c, c->pages->id);
  while (c->nfds) close(c->fds[--c->nfds]);
  free(c->in); free(c->out); free(c->text); free(c);
}
