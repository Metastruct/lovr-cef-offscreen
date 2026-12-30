/* What the library and cefoff-host say to each other: a stream socket with a header, then len bytes. Both ends are built
 * together (WIRE_VERSION guards against a mix). File descriptors (shared memory) travel with the header they belong to. */
#ifndef CEFOFF_WIRE_H
#define CEFOFF_WIRE_H
#include <stdint.h>
#define WIRE_VERSION 2
#define WIRE_FD 3
#define WIRE_MAX (32u << 20)

typedef struct wire_msg { uint32_t len, type, page; int32_t a, b, c, d, e; } wire_msg;

enum { /* to the host */
  W_OPEN = 1,  /* a,b size, c fps, d flags, e background, text url; with CEFOFF_PAGE_GPU 64 hex digits before it */
  W_CLOSE, W_LOAD, W_RESIZE, W_FPS, W_HIDE, W_NAV /* a: 0 back 1 forward 2 reload 3 stop */, W_ZOOM /* a: factor * 1000 */,
  W_JS, W_ACK /* a: buffer */, W_FOCUS, W_MOVE /* a,b,c mods, d leave */, W_BUTTON /* a,b,c button|down<<8|clicks<<16, d mods */,
  W_GPU_FREE /* a: set, b: image */,
  W_WHEEL /* a,b,c dx,d dy,e mods */, W_KEY /* a key,b down,c mods */, W_TEXT, W_QUIT
};
enum { /* to the library: events use their cefoff_event_type, plus */
  W_FRAME = 100, /* a buffer number, b,c size, payload rects; the first of a buffer brings its memory */
  W_AUDIO,       /* brings the sound ring */
  W_GPU_IMAGE,   /* a set, b image, c,d size, e mipmaps, payload uint64_t bytes; brings its memory; CEFOFF_GPU_IMAGES of them */
  W_GPU_FRAME    /* a set, b image: a new picture is in it */
};

#define AUDIO_RATE 48000
#define AUDIO_FRAMES 65536 /* a power of two */
typedef struct audio_ring {
  uint64_t written, read; /* frames ever; atomic, one writer (host), one reader (library) */
  float samples[AUDIO_FRAMES * 2];
} audio_ring;
#endif
