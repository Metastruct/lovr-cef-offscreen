/* cef-offscreen: web pages as pixels, for games and tools. Plain C, Linux.
 *
 * Chromium (CEF) runs in a helper process, `cefoff-host`. This library starts it, talks to it over a socket and maps the
 * pages' pixels and sound from shared memory. It links nothing of CEF, so a browser crash cannot take the program down.
 *
 * Threads: call everything for one context from one thread. No call waits for the browser, except cefoff_stop.
 * Typical frame: cefoff_poll until it returns 0; per page cefoff_frame, upload the dirty rectangles, cefoff_frame_done.
 *
 * Everything that comes out of a page (titles, URLs, messages, console lines) is text a website chose. Do not trust it.
 */
#ifndef CEFOFF_H
#define CEFOFF_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#ifndef CEFOFF_API
#define CEFOFF_API __attribute__((visibility("default")))
#endif

#define CEFOFF_VERSION 2 /* raised when this header changes incompatibly */

typedef struct cefoff cefoff;

/* Set size = sizeof(cefoff_config) and zero the rest; NULL / 0 means the default. */
typedef struct cefoff_config {
  uint32_t size;
  uint32_t flags;           /* CEFOFF_NO_SANDBOX */
  const char *host_path;    /* cefoff-host; default: next to this library */
  const char *cef_dir;      /* holds libcef.so, the .pak files, icudtl.dat, locales/; default: "cef" next to this library */
  const char *profile_dir;  /* keep cookies and logins here; default: nothing is kept */
  const char *locale;       /* e.g. "en-US" */
  const char *switches;     /* more Chromium switches, one per line, e.g. "--remote-debugging-port=9222" */
} cefoff_config;
/* Without Chromium's sandbox a hostile page needs one bug less. Only for systems without unprivileged user namespaces. */
#define CEFOFF_NO_SANDBOX 1u

typedef struct cefoff_page_config {
  uint32_t size;
  uint32_t flags;           /* CEFOFF_PAGE_* */
  int32_t width, height;    /* pixels, 1..8192 */
  int32_t fps;              /* at most, 1..60; default 30 */
  uint32_t background;      /* 0xAARRGGBB while the page has none; default opaque white */
  const char *url;
  const char *gpu;          /* with CEFOFF_PAGE_GPU: the Vulkan device's deviceUUID and driverUUID as 64 hex digits */
} cefoff_page_config;
#define CEFOFF_PAGE_RGBA 1u        /* pixels as R,G,B,A bytes instead of B,G,R,A (converted in the helper process) */
#define CEFOFF_PAGE_TRANSPARENT 2u /* keep the page's transparency; colours are premultiplied by alpha */
#define CEFOFF_PAGE_AUDIO 4u       /* sound for cefoff_audio; without it the page is mute */
#define CEFOFF_PAGE_FILE_URLS 8u   /* allow file:// pages; otherwise only http, https, data, blob and about */
#define CEFOFF_PAGE_CONSOLE 16u    /* send the page's console lines as CEFOFF_CONSOLE */
#define CEFOFF_PAGE_GPU 32u        /* pictures as Vulkan images (cefoff_gpu_frame), not in memory. Needs a Wayland session.
                                    * CEFOFF_GPU_FAILED comes if it cannot be: close the page and open it without this */

typedef enum cefoff_event_type {
  CEFOFF_READY = 1,     /* the browser is up (pages opened earlier simply waited) */
  CEFOFF_HOST_GONE,     /* the helper ended: all pages are gone. text: why. Call cefoff_stop */
  CEFOFF_CLOSED,        /* a page is gone */
  CEFOFF_TITLE,         /* text */
  CEFOFF_URL,           /* text: the main page's address */
  CEFOFF_LOADING,       /* a: loading now, b: 1 can go back | 2 can go forward */
  CEFOFF_LOADED,        /* a: HTTP status of the main page (0 for data: and the like) */
  CEFOFF_LOAD_ERROR,    /* a: Chromium's net error (negative), text: its name and the URL */
  CEFOFF_CURSOR,        /* text: CSS name: default, pointer, text, ... */
  CEFOFF_TEXT_INPUT,    /* a: 1 a text field has focus (show an on-screen keyboard), 0 not */
  CEFOFF_MESSAGE,       /* text: what the main page passed to window.cefoff.post(string) */
  CEFOFF_CONSOLE,       /* a: 1 debug 2 info 3 warning 4 error, text */
  CEFOFF_FULLSCREEN,    /* a: the page wants (1) or leaves (0) full screen */
  CEFOFF_GPU_FAILED,    /* text: why there are no (more) pictures from a CEFOFF_PAGE_GPU page */
  CEFOFF_PAGE_CRASHED   /* the page's process died, text: why; cefoff_reload tries again */
} cefoff_event_type;

typedef struct cefoff_event {
  int32_t type;
  uint32_t page;
  int32_t a, b;
  const char *text;     /* UTF-8, never NULL, valid until the next cefoff_poll */
} cefoff_event;

typedef struct cefoff_rect { int32_t x, y, w, h; } cefoff_rect;
#define CEFOFF_MAX_RECTS 16

typedef struct cefoff_frame_info {
  const uint8_t *pixels;/* whole page, top row first, valid until cefoff_frame_done or the next cefoff_poll */
  int32_t width, height, stride;
  int32_t resized;      /* 1: other size than the frame before (or the first): one rectangle covers all */
  int32_t rect_count;
  cefoff_rect rects[CEFOFF_MAX_RECTS]; /* what changed since the last frame you were given; always inside the page */
} cefoff_frame_info;

/* 0 and *out on success, else -1 and cefoff_error(). Returns at once; CEFOFF_READY or CEFOFF_HOST_GONE follows. */
CEFOFF_API int cefoff_start(const cefoff_config *config, cefoff **out);
/* Ends the browser and all its processes and frees everything. Waits, normally some 100 ms, at most about 4 s. */
CEFOFF_API void cefoff_stop(cefoff *c);
/* Asks the browser to end without waiting: CEFOFF_HOST_GONE follows, and then cefoff_stop takes no time. */
CEFOFF_API void cefoff_quit(cefoff *c);
CEFOFF_API const char *cefoff_error(void);  /* why the last cefoff_start or cefoff_open in this thread failed */
CEFOFF_API int cefoff_version(void);
CEFOFF_API int cefoff_host_pid(cefoff *c);

CEFOFF_API int cefoff_poll(cefoff *c, cefoff_event *e); /* 1: *e is the next event, 0: none */

CEFOFF_API uint32_t cefoff_open(cefoff *c, const cefoff_page_config *config); /* the page's id, 0 on failure */
/* Calls on a page that is gone do nothing. */
CEFOFF_API void cefoff_close(cefoff *c, uint32_t page);
CEFOFF_API void cefoff_load(cefoff *c, uint32_t page, const char *url);
CEFOFF_API void cefoff_resize(cefoff *c, uint32_t page, int width, int height);
CEFOFF_API void cefoff_set_fps(cefoff *c, uint32_t page, int fps);
CEFOFF_API void cefoff_hide(cefoff *c, uint32_t page, int hidden); /* a hidden page draws nothing and costs little */
CEFOFF_API void cefoff_back(cefoff *c, uint32_t page);
CEFOFF_API void cefoff_forward(cefoff *c, uint32_t page);
CEFOFF_API void cefoff_reload(cefoff *c, uint32_t page);
CEFOFF_API void cefoff_stop_load(cefoff *c, uint32_t page);
CEFOFF_API void cefoff_zoom(cefoff *c, uint32_t page, double factor); /* 1 = 100 % */
CEFOFF_API void cefoff_js(cefoff *c, uint32_t page, const char *code); /* runs in the main frame; answers: window.cefoff.post */

/* 1: *f is a frame you have not seen. Until cefoff_frame_done the browser does not touch it (changes are collected). */
CEFOFF_API int cefoff_frame(cefoff *c, uint32_t page, cefoff_frame_info *f);
CEFOFF_API void cefoff_frame_done(cefoff *c, uint32_t page);

/* Pages with CEFOFF_PAGE_GPU: 1 and *f when there is a new picture. It lies in one of CEFOFF_GPU_IMAGES images; a page that
 * changes size gets a new set of them. Import each fd once (VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, a dedicated allocation of
 * `bytes`) for an image made exactly so: 2D, VK_FORMAT_B8G8R8A8_SRGB, width x height, `mipmaps` levels, 1 layer, 1 sample,
 * optimal tiling, usage TRANSFER_SRC | TRANSFER_DST | SAMPLED, exclusive, no flags. Before reading a new picture: a barrier from
 * VK_QUEUE_FAMILY_EXTERNAL and VK_IMAGE_LAYOUT_GENERAL to your queue family and layout. The picture is complete, no semaphore needed.
 * When your GPU has finished the last frame that reads it, give it back with cefoff_gpu_free; until then it stays as it is. */
#define CEFOFF_GPU_IMAGES 4
typedef struct cefoff_gpu_frame_info {
  int32_t set, image;       /* the picture is in this image of this set */
  int32_t width, height, mipmaps;
  int32_t new_set;          /* 1: the set is new, and fds are yours to import or close. Forget the older set */
  int32_t fds[CEFOFF_GPU_IMAGES];
  uint64_t bytes;
} cefoff_gpu_frame_info;
CEFOFF_API int cefoff_gpu_frame(cefoff *c, uint32_t page, cefoff_gpu_frame_info *f);
CEFOFF_API void cefoff_gpu_free(cefoff *c, uint32_t page, int set, int image);

/* Interleaved stereo float samples, 48000 Hz; returns the frames written. A backlog over 0.25 s is dropped to 0.1 s. */
CEFOFF_API int cefoff_audio(cefoff *c, uint32_t page, float *samples, int max_frames);

#define CEFOFF_SHIFT 1
#define CEFOFF_CTRL 2
#define CEFOFF_ALT 4
#define CEFOFF_REPEAT 8 /* keys: held down */
CEFOFF_API void cefoff_focus(cefoff *c, uint32_t page, int focused); /* keys only reach a focused page */
CEFOFF_API void cefoff_mouse_move(cefoff *c, uint32_t page, int x, int y, int mods);
CEFOFF_API void cefoff_mouse_leave(cefoff *c, uint32_t page);
/* button: 0 left, 1 middle, 2 right; clicks: 1, or 2 for the second press and release of a double click */
CEFOFF_API void cefoff_mouse_button(cefoff *c, uint32_t page, int x, int y, int button, int down, int clicks, int mods);
CEFOFF_API void cefoff_wheel(cefoff *c, uint32_t page, int x, int y, int dx, int dy, int mods); /* pixels; dy > 0: up */
/* key: a Windows virtual key code (letters and digits are their ASCII capitals, 8 backspace, 13 enter, 37..40 arrows).
 * Send cefoff_key for every key, and cefoff_text for the text the keys produce. Enter needs no text. */
CEFOFF_API void cefoff_key(cefoff *c, uint32_t page, int key, int down, int mods);
CEFOFF_API void cefoff_text(cefoff *c, uint32_t page, const char *utf8);

#ifdef __cplusplus
}
#endif
#endif
