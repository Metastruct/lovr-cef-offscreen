# lovr-cef-offscreen

Web pages as pixels, for games and tools on Linux: a small C library (`libcefoff.so`, no dependencies) and a helper process
(`cefoff-host`) that runs Chromium through [CEF](https://github.com/chromiumembedded/cef). The program gets each page's
picture (with the rectangles that changed) and sound from shared memory, and sends mouse, keys, text and JavaScript.

**A proof of concept**: made for [mesta on LÖVR](https://github.com/Metastruct/mesta-src), itself one, and its interface may change without notice.
It needs neither mesta nor LÖVR. The other mesta, [on Godot](https://github.com/Metastruct/godot-mesta), does not use it.
The library, its files and folders are called `cefoff` and `cef-offscreen`.

- A browser crash is an event, not the end of your program. If your program dies, the browser ends too.
- No call waits for the browser, except `cefoff_stop`. No engine's types: use it from C, C++, LuaJIT (`bindings/cefoff.lua`) or any FFI.
- Works in a Wayland session (Chromium draws on the graphics card) and with no display at all (drawn by the processor). Not on plain X11:
  that counts as no display.
- With Vulkan, pictures can stay on the graphics card: `CEFOFF_PAGE_GPU`, `cefoff_gpu_frame`.

`include/cefoff.h` is the documentation of the API; `test/test.c` uses all of it.

## Build

Needs cmake 3.21, ninja, a C++20 compiler, Vulkan's headers (`libvulkan-dev`), and curl for the CEF download (332 MB, 1.5 GB unpacked).

```sh
tools/get_cef.sh
cmake -S . -B build -G Ninja && ninja -C build
build/out/cefoff-test build/out/cef           # about 8 seconds, needs no network; --bench measures
tools/install.sh /some/folder                 # libcefoff.so, cefoff-host and a link to CEF
```

With CEF unpacked elsewhere: `-DCEF_ROOT=...`. A program that ships this needs `libcefoff.so`, `cefoff-host` and, in one folder,
the contents of CEF's `Release` and `Resources`. After changing the header or `bindings/cefoff.in.lua`, run `tools/make_lua.sh`.

## Use

```c
cefoff_config cfg = { .size = sizeof cfg, .cef_dir = "/some/folder/cef" };
cefoff *c;
if (cefoff_start(&cfg, &c)) puts(cefoff_error());
cefoff_page_config page = { .size = sizeof page, .width = 1280, .height = 720, .url = "https://example.org" };
uint32_t id = cefoff_open(c, &page);
/* every frame */
cefoff_event e;
while (cefoff_poll(c, &e)) { /* titles, load errors, crashes ... */ }
cefoff_frame_info f;
if (cefoff_frame(c, id, &f)) { /* upload f.rects of f.pixels */ cefoff_frame_done(c, id); }
```

## Good to know

- Pages run in Chromium's sandbox, which needs unprivileged user namespaces (Debian's default; Ubuntu wants an AppArmor
  profile for `cefoff-host`). Without them the start fails with a reason; `CEFOFF_NO_SANDBOX` is there, but is unsafe for the open web.
- Unless `profile_dir` is set, nothing is kept: a folder in `~/.cache/cef-offscreen` holds the run's files and is removed at its
  end; one left by a crash goes at the next start. KWallet and the GNOME keyring are not used.
- Refused for every page: camera, microphone, other permissions, downloads, file dialogs, alert boxes, new windows (a
  clicked link that wants one opens in place), addresses that are not http, https, data, blob or about.
- CEF's own builds have no H.264 or AAC.
- `cefoff_frame` copies pixels through memory: 1280x720 changing completely 60 times a second costs the program about 0.02 ms a poll plus
  its own upload. `cefoff_gpu_frame` copies nothing in the program: the helper copies CEF's buffer into Vulkan images that both
  share, makes the mipmaps, and says when it is done. Tested with NVIDIA 620.70 only. Both must use the same device and driver; when it
  cannot be, `CEFOFF_GPU_FAILED` comes, and the page has to be opened again without the flag. An example in C is mesta's engine
  (`importTexture` in LÖVR's `gpu_vk.c`).
- Built against CEF's API version 15600, so later CEF builds should work without a rebuild of the host; tested only with 156.0.14.

## Licences

This code: MIT (`LICENSE`). CEF: BSD-3-Clause, "Copyright (c) 2008-2020 Marshall A. Greenblatt. Portions Copyright (c) 2006-2009
Google Inc." (`LICENSE.txt` in its distribution); `cefoff-host` contains CEF's C++ wrapper under that licence. Chromium and its many
parts: `CREDITS.html` in the CEF distribution. Ship both files with CEF.
