/* Drives the library like a game would, against pages of its own (no network). cefoff-test [cef folder] [--bench] */
#define _GNU_SOURCE
#include "cefoff.h"
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static cefoff *c;
static int failed;
static char title[4096], message[4096], cursor[64], gone[256];
static int gpu_failed, loaded, text_input, closed, ready, errors, loading_error;
static uint8_t *img; static int W, H, frames, resized; static cefoff_rect last; static int last_rects; static long last_area;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static void nap(int ms) { nanosleep(&(struct timespec){ms / 1000, (ms % 1000) * 1000000L}, NULL); }
#define CHECK(ok, ...) do { int good = (ok); printf("%s  ", good ? "ok  " : "FAIL"); printf(__VA_ARGS__); puts(""); if (!good) failed++; } while (0)

static void pump(uint32_t page) {
  cefoff_event e;
  while (cefoff_poll(c, &e)) switch (e.type) {
    case CEFOFF_READY: ready = 1; break;
    case CEFOFF_TITLE: snprintf(title, sizeof title, "%s", e.text); break;
    case CEFOFF_MESSAGE: snprintf(message, sizeof message, "%s", e.text); break;
    case CEFOFF_CURSOR: snprintf(cursor, sizeof cursor, "%s", e.text); break;
    case CEFOFF_LOADED: loaded++; break;
    case CEFOFF_TEXT_INPUT: text_input = e.a; break;
    case CEFOFF_CLOSED: closed++; break;
    case CEFOFF_LOAD_ERROR: loading_error = e.a; break;
    case CEFOFF_CONSOLE: if (e.a >= 4) { errors++; printf("      page error: %s\n", e.text); } break;
    case CEFOFF_GPU_FAILED: gpu_failed = 1; break;
    case CEFOFF_HOST_GONE: snprintf(gone, sizeof gone, "%s", e.text); break;
  }
  cefoff_frame_info f;
  if (!cefoff_frame(c, page, &f)) return;
  if (f.resized) { W = f.width; H = f.height; img = realloc(img, (size_t)W * (size_t)H * 4); resized++; }
  last_area = 0;
  for (int i = 0; i < f.rect_count; i++) {
    cefoff_rect r = f.rects[i];
    for (int y = r.y; y < r.y + r.h; y++) memcpy(img + (y * W + r.x) * 4, f.pixels + y * f.stride + r.x * 4, (size_t)r.w * 4);
    last = r; last_area += (long)r.w * r.h;
  }
  last_rects = f.rect_count;
  frames++;
  cefoff_frame_done(c, page);
}
#define WAIT(page, cond, seconds) ({ double end_ = now() + (seconds); while (!(cond) && now() < end_ && !gone[0]) { pump(page); nap(2); } pump(page); (cond); })
static int is(int x, int y, int r, int g, int b) {
  if (!img || x >= W || y >= H) return 0;
  const uint8_t *p = img + (y * W + x) * 4;
  return abs(p[0] - r) < 3 && abs(p[1] - g) < 3 && abs(p[2] - b) < 3;
}
static void click(uint32_t p, int x, int y) {
  cefoff_mouse_move(c, p, x, y, 0);
  cefoff_mouse_button(c, p, x, y, 0, 1, 1, 0);
  cefoff_mouse_button(c, p, x, y, 0, 0, 1, 0);
}
static void press(uint32_t p, int key, int mods) { cefoff_key(c, p, key, 1, mods); cefoff_key(c, p, key, 0, mods); }

/* every process below pid, itself included */
static int family(int pid, int *out, int n, int max) {
  if (n < max) out[n++] = pid;
  DIR *d = opendir("/proc");
  for (struct dirent *e; d && (e = readdir(d));) {
    int p = atoi(e->d_name), parent = 0;
    char path[64], line[512];
    if (p <= 0) continue;
    snprintf(path, sizeof path, "/proc/%d/stat", p);
    FILE *f = fopen(path, "r");
    if (!f) continue;
    char *q = fgets(line, sizeof line, f) ? strrchr(line, ')') : NULL;
    if (q) sscanf(q + 1, " %*c %d", &parent);
    fclose(f);
    if (parent == pid) n = family(p, out, n, max);
  }
  if (d) closedir(d);
  return n;
}
static int alive(const int *p, int n) {
  int k = 0;
  for (int i = 0; i < n; i++) {
    char path[64], line[512]; snprintf(path, sizeof path, "/proc/%d/stat", p[i]);
    FILE *f = fopen(path, "r");
    if (!f) continue;
    char *q = fgets(line, sizeof line, f) ? strrchr(line, ')') : NULL;
    if (q && q[2] != 'Z') k++;
    fclose(f);
  }
  return k;
}
static int all_gone(const int *p, int n, double s) { double end = now() + s; while (alive(p, n) && now() < end) nap(10); return !alive(p, n); }

static const char PAGE[] =
  "data:text/html;charset=utf-8,<!doctype html><title>start</title><style>body{margin:0;background:%23204080;height:3000px;font:16px sans-serif}"
  "*{box-sizing:border-box}button,input,select,%23box{position:absolute;left:20px;width:200px;height:40px;border:0;margin:0}"
  "button{top:20px;background:%23ff0000}input{top:80px}select{top:140px}%23box{left:300px;top:20px;width:50px;height:50px;background:%2300ff00}</style>"
  "<button onclick=\"document.title='clicked '+(++n)\"></button><input id=i onkeydown=\"if(event.key=='Enter')cefoff.post(event.code+':'+this.value)\">"
  "<select onchange=\"document.title='chose '+this.value\"><option>one<option>two<option>three</select><div id=box></div>"
  "<script>var n=0;onscroll=()=>document.title='scroll '+Math.round(scrollY)</script>";

static int start(const char *dir) {
  cefoff_config g = {.size = sizeof g, .cef_dir = dir};
  gone[0] = 0; ready = 0;
  return cefoff_start(&g, &c);
}
static uint32_t open_page(const char *url, int w, int h, int fps, uint32_t flags) {
  cefoff_page_config g = {.size = sizeof g, .width = w, .height = h, .fps = fps, .flags = flags, .url = url};
  loaded = frames = 0; free(img); img = NULL;
  return cefoff_open(c, &g);
}

static void bench(void) {
  uint32_t p = open_page("data:text/html,<body style='margin:0;overflow:hidden'><canvas id=c width=1280 height=720></canvas><script>"
    "var g=c.getContext('2d');(function f(t){g.fillStyle='hsl('+(t/10)%25360+',80%25,50%25)';g.fillRect(0,0,1280,720);requestAnimationFrame(f)})(0)</script>",
    1280, 720, 60, CEFOFF_PAGE_RGBA);
  WAIT(p, frames > 10, 10);
  int f0 = frames; double t0 = now(), worst = 0, sum = 0; int n = 0;
  while (now() - t0 < 5) { double a = now(); pump(p); double d = now() - a; sum += d; n++; if (d > worst) worst = d; nap(1); }
  printf("bench 1280x720, everything changing: %.1f frames/s, per poll %.3f ms on average, %.2f ms at worst\n", (frames - f0) / 5.0, sum / n * 1e3, worst * 1e3);
  cefoff_close(c, p); WAIT(p, closed > 0, 3);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char *dir = argc > 1 && argv[1][0] != '-' ? argv[1] : NULL;
  if (argc > 2 && !strcmp(argv[2], "--orphan")) { /* a program that dies without a goodbye; tells its helper's pid */
    if (start(dir)) return 1;
    uint32_t p = open_page(PAGE, 640, 360, 30, 0);
    WAIT(p, frames > 0, 15);
    printf("%d\n", cefoff_host_pid(c));
    fflush(stdout);
    pause();
  }
  CHECK(start("/nonexistent") && strstr(cefoff_error(), "not found"), "no CEF: refused (%s)", cefoff_error());
  double t0 = now();
  if (start(dir)) { printf("FAIL  start: %s\n", cefoff_error()); return 1; }
  uint32_t p = open_page(PAGE, 640, 360, 60, CEFOFF_PAGE_RGBA | CEFOFF_PAGE_AUDIO | CEFOFF_PAGE_CONSOLE);
  WAIT(p, ready && loaded && is(600, 300, 0x20, 0x40, 0x80), 20);
  if (gone[0]) { printf("FAIL  the browser ended: %s\n", gone); return 1; }
  CHECK(W == 640 && H == 360 && is(600, 300, 0x20, 0x40, 0x80) && is(30, 30, 255, 0, 0) && is(310, 30, 0, 255, 0), "pixels, %.2f s after the start", now() - t0);
  if (argc > 2 && !strcmp(argv[2], "--bench")) { bench(); cefoff_stop(c); return 0; }
  CHECK(!strcmp(title, "start"), "title");

  cefoff_focus(c, p, 1);
  click(p, 50, 40);
  CHECK(WAIT(p, !strcmp(title, "clicked 1"), 3), "click");
  click(p, 100, 100);
  CHECK(WAIT(p, text_input == 1, 3), "a text field asks for a keyboard");
  CHECK(WAIT(p, !strcmp(cursor, "text"), 3), "cursor shape over it");
  cefoff_text(c, p, "hey \xc3\xa4\xe2\x82\xacx"); press(p, 8, 0); cefoff_text(c, p, "\xf0\x9f\x98\x80"); press(p, 13, 0);
  CHECK(WAIT(p, message[0], 3) && !strcmp(message, "Enter:hey \xc3\xa4\xe2\x82\xac\xf0\x9f\x98\x80"), "typing, backspace, enter, message: %s", message);
  message[0] = 0;
  press(p, 'A', CEFOFF_CTRL); cefoff_text(c, p, "z"); press(p, 13, 0);
  CHECK(WAIT(p, message[0], 3) && !strcmp(message, "Enter:z"), "ctrl+A replaces: %s", message);

  WAIT(p, 0, 0.7);
  int f0 = frames;
  cefoff_js(c, p, "box.style.background='#ffff00'");
  CHECK(WAIT(p, is(310, 30, 255, 255, 0), 3) && frames > f0 && last_area < 640 * 360 / 4, "javascript; a small change sends a small part (%d,%d %dx%d)", last.x, last.y, last.w, last.h);

  uint8_t before[4]; memcpy(before, img + (200 * W + 40) * 4, 4);
  click(p, 100, 160);
  CHECK(WAIT(p, memcmp(before, img + (200 * W + 40) * 4, 4), 3), "a drop-down list is drawn over the page");
  press(p, 40, 0); press(p, 13, 0);
  CHECK(WAIT(p, !strcmp(title, "chose two"), 3), "choosing from it (%s)", title);
  CHECK(WAIT(p, is(40, 200, 0x20, 0x40, 0x80), 3), "and the page is back under it");

  cefoff_mouse_move(c, p, 500, 200, 0);
  cefoff_wheel(c, p, 500, 200, 0, -120, 0);
  CHECK(WAIT(p, !strcmp(title, "scroll 120"), 3), "wheel (%s)", title);

  resized = 0;
  cefoff_resize(c, p, 800, 500);
  CHECK(WAIT(p, resized && W == 800 && H == 500 && is(700, 490, 0x20, 0x40, 0x80), 3), "resize");

  float s[4800 * 2]; double sum = 0; int n = -4800, cross = 0; /* skip the click of the start */ float prev = 0;
  cefoff_js(c, p, "a=new AudioContext();o=a.createOscillator();o.frequency.value=440;o.connect(a.destination);o.start()");
  double end = now() + 6;
  while (n < 48000 && now() < end) {
    pump(p);
    int got = cefoff_audio(c, p, s, 4800);
    for (int i = 0; i < got; i++) { float v = s[i * 2]; if (n > -4800 || v != 0) { if (n >= 0) { sum += (double)v * v; if (prev <= 0 && v > 0) cross++; } prev = v; n++; } }
    nap(5);
  }
  CHECK(n >= 48000 && fabs(cross * 48000.0 / n - 440) < 2 && sum / n > 0.1, "sound: %d Hz, level %.2f", n > 0 ? (int)(cross * 48000.0 / n + 0.5) : 0, sqrt(sum / (n > 0 ? n : 1)));
  cefoff_js(c, p, "o.stop()");

  loading_error = 0;
  cefoff_load(c, p, "file:///etc/passwd");
  CHECK(WAIT(p, loading_error, 3), "file:// refused");

  { /* a device that is not there: an answer, not silence (real pictures are tested by a program with Vulkan) */
    cefoff_page_config g = {.size = sizeof g, .width = 64, .height = 64, .flags = CEFOFF_PAGE_GPU, .url = "about:blank"};
    CHECK(!cefoff_open(c, &g), "GPU page without a device: refused (%s)", cefoff_error());
    g.gpu = "0000000000000000000000000000000000000000000000000000000000000000";
    uint32_t q = cefoff_open(c, &g);
    CHECK(q && WAIT(q, gpu_failed, 5), "GPU page for an unknown device: gpu_failed");
    int before = closed;
    cefoff_close(c, q);
    WAIT(q, closed > before, 5);
    closed = before;
  }

  uint32_t q = open_page("data:text/html,<body style='background:transparent'>", 100, 100, 30, CEFOFF_PAGE_TRANSPARENT);
  CHECK(WAIT(q, frames > 0, 5) && img[3] == 0, "a second page, transparent");
  closed = 0; cefoff_close(c, q);
  CHECK(WAIT(p, closed == 1, 3), "closing it");

  int kin[64], k = family(cefoff_host_pid(c), kin, 0, 64);
  double t = now();
  cefoff_quit(c);
  WAIT(p, gone[0], 4);
  CHECK(strstr(gone, "code 0") != NULL, "quit without waiting: %s", gone);
  cefoff_stop(c);
  t = now() - t;
  CHECK(all_gone(kin, k, 1), "stop: %d processes gone in %.2f s", k, t);

  start(dir); p = open_page(PAGE, 640, 360, 30, 0);
  WAIT(p, frames > 0, 15);
  k = family(cefoff_host_pid(c), kin, 0, 64);
  kill(cefoff_host_pid(c), SIGKILL);
  WAIT(p, gone[0], 3);
  CHECK(strstr(gone, "signal 9") && all_gone(kin, k, 3), "the helper is killed: %s, %d of %d processes left", gone, alive(kin, k), k);
  CHECK(cefoff_open(c, &(cefoff_page_config){.size = sizeof(cefoff_page_config), .width = 1, .height = 1}) == 0, "no pages after that");
  cefoff_stop(c);

  int fd[2]; char self[4096], text[32] = "";
  ssize_t len = readlink("/proc/self/exe", self, sizeof self - 1);
  if (pipe(fd) || len < 0) return 1;
  self[len] = 0;
  pid_t child = fork();
  if (!child) { dup2(fd[1], 1); close(fd[0]); close(fd[1]); execl(self, self, dir ? dir : "", "--orphan", (char *)NULL); _exit(1); }
  close(fd[1]);
  int host = read(fd[0], text, sizeof text - 1) > 0 ? atoi(text) : 0;
  k = host ? family(host, kin, 0, 64) : 0;
  kill(child, SIGKILL); waitpid(child, NULL, 0);
  CHECK(host && all_gone(kin, k, 5), "the program is killed: %d of %d processes left", alive(kin, k), k);
  /* a pipe the helper kept would never end */
  CHECK(read(fd[0], text, 1) == 0, "the helper holds none of the program's files");

  CHECK(errors == 0, "no page errors");
  printf(failed ? "%d FAILED\n" : "all passed\n", failed);
  return failed != 0;
}
