// cefoff-host: Chromium (CEF) without a window, driven by the library over a socket (src/wire.h). Also runs as Chromium's
// own child processes (renderer, GPU, ...), which CefExecuteProcess handles.
//
// Pixels: OnPaint copies what changed into a private copy of the page. When the library is done with the shared buffer,
// everything that changed since goes there in one go. So the program never sees half a frame, and a slow program only
// skips frames. Threads: all browser work is on CEF's UI thread (= main); one thread reads the socket, one writes it.
#include <errno.h>
#include <fcntl.h>
#include <linux/close_range.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <sys/un.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cefoff.h"
#include "include/base/cef_bind.h"
#include "include/base/cef_callback.h"
#include "include/cef_app.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_command_line.h"
#include "include/cef_parser.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"
#include "gpu.h"
#include "wire.h"

namespace fs = std::filesystem;

namespace {

// ---- the socket's writing side: a queue, so the UI thread never waits for the program ----
struct Out { wire_msg m; std::string data; int fd; };
std::mutex g_out_lock;
std::condition_variable g_out_wake;
std::deque<Out> g_out;
size_t g_out_bytes = 0;
bool g_out_done = false;

void Send(wire_msg m, const std::string& data = "", int fd = -1) {
  std::lock_guard<std::mutex> lock(g_out_lock);
  // a page that floods us while the program is busy loses its messages, not our memory
  if (g_out_bytes > (16u << 20) && (m.type == CEFOFF_MESSAGE || m.type == CEFOFF_CONSOLE || m.type == CEFOFF_TITLE)) return;
  m.len = static_cast<uint32_t>(data.size());
  g_out_bytes += data.size() + sizeof(Out);
  g_out.push_back({m, data, fd});
  g_out_wake.notify_one();
}

void Event(int type, uint32_t page, int a = 0, int b = 0, std::string text = "") {
  if (text.size() > (1u << 20)) text.resize(1u << 20);
  wire_msg m{};
  m.type = static_cast<uint32_t>(type); m.page = page; m.a = a; m.b = b;
  Send(m, text);
}

bool WriteAll(const char* p, size_t n, int fd) {
  while (n) {
    iovec iov{const_cast<char*>(p), n};
    msghdr mh{};
    mh.msg_iov = &iov; mh.msg_iovlen = 1;
    alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof(int))] = {};
    if (fd >= 0) {
      mh.msg_control = ctl; mh.msg_controllen = sizeof ctl;
      cmsghdr* h = CMSG_FIRSTHDR(&mh);
      h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
      memcpy(CMSG_DATA(h), &fd, sizeof fd);
    }
    ssize_t r = sendmsg(WIRE_FD, &mh, MSG_NOSIGNAL);
    if (r < 0) { if (errno == EINTR) continue; return false; }
    fd = -1;
    p += r; n -= static_cast<size_t>(r);
  }
  return true;
}

void Writer() {
  bool ok = true;
  for (;;) {
    Out o;
    {
      std::unique_lock<std::mutex> lock(g_out_lock);
      g_out_wake.wait(lock, [] { return !g_out.empty() || g_out_done; });
      if (g_out.empty()) return;
      o = std::move(g_out.front());
      g_out.pop_front();
      g_out_bytes -= o.data.size() + sizeof(Out);
    }
    ok = ok && WriteAll(reinterpret_cast<char*>(&o.m), sizeof o.m, o.fd) && WriteAll(o.data.data(), o.data.size(), -1);
    if (o.fd >= 0) close(o.fd);
  }
}

// memory both sides see; sealed, so the program can rely on its size
void* SharedMemory(const char* name, size_t bytes, int* fd) {
  *fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (*fd < 0) return nullptr;
  void* p = MAP_FAILED;
  if (!ftruncate(*fd, static_cast<off_t>(bytes)) && !fcntl(*fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL))
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, *fd, 0);
  if (p == MAP_FAILED) { close(*fd); *fd = -1; return nullptr; }
  return p;
}

const char* CursorName(cef_cursor_type_t t) {
  switch (t) {
    case CT_CROSS: return "crosshair";
    case CT_HAND: return "pointer";
    case CT_IBEAM: return "text";
    case CT_WAIT: return "wait";
    case CT_HELP: return "help";
    case CT_EASTRESIZE: case CT_WESTRESIZE: case CT_EASTWESTRESIZE: return "ew-resize";
    case CT_NORTHRESIZE: case CT_SOUTHRESIZE: case CT_NORTHSOUTHRESIZE: return "ns-resize";
    case CT_NORTHEASTRESIZE: case CT_SOUTHWESTRESIZE: case CT_NORTHEASTSOUTHWESTRESIZE: return "nesw-resize";
    case CT_NORTHWESTRESIZE: case CT_SOUTHEASTRESIZE: case CT_NORTHWESTSOUTHEASTRESIZE: return "nwse-resize";
    case CT_COLUMNRESIZE: return "col-resize";
    case CT_ROWRESIZE: return "row-resize";
    case CT_MOVE: return "move";
    case CT_VERTICALTEXT: return "vertical-text";
    case CT_CELL: return "cell";
    case CT_CONTEXTMENU: return "context-menu";
    case CT_ALIAS: return "alias";
    case CT_PROGRESS: return "progress";
    case CT_NODROP: return "no-drop";
    case CT_COPY: return "copy";
    case CT_NONE: return "none";
    case CT_NOTALLOWED: return "not-allowed";
    case CT_ZOOMIN: return "zoom-in";
    case CT_ZOOMOUT: return "zoom-out";
    case CT_GRAB: return "grab";
    case CT_GRABBING: return "grabbing";
    default: return "default";
  }
}

// X11 key codes for Windows virtual keys: Chromium on Linux derives KeyboardEvent.code from them
int NativeKey(int vk) {
  static const char rows[][14] = {"1234567890", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"};
  static const int first[] = {10, 24, 38, 52};
  if (vk > 0 && vk < 128)
    for (int r = 0; r < 4; r++)
      if (const char* p = strchr(rows[r], vk)) return first[r] + static_cast<int>(p - rows[r]);
  if (vk >= 112 && vk <= 121) return 67 + vk - 112;  // F1..F10
  switch (vk) {
    case 8: return 22; case 9: return 23; case 13: return 36; case 16: return 50; case 17: return 37; case 18: return 64;
    case 20: return 66; case 27: return 9; case 32: return 65; case 33: return 112; case 34: return 117; case 35: return 115;
    case 36: return 110; case 37: return 113; case 38: return 111; case 39: return 114; case 40: return 116;
    case 45: return 118; case 46: return 119; case 122: return 95; case 123: return 96;
    case 186: return 47; case 187: return 21; case 188: return 59; case 189: return 20; case 190: return 60; case 191: return 61;
    case 192: return 49; case 219: return 34; case 220: return 51; case 221: return 35; case 222: return 48;
  }
  return 0;
}

uint32_t Mods(int m) {
  uint32_t f = 0;
  if (m & CEFOFF_SHIFT) f |= EVENTFLAG_SHIFT_DOWN;
  if (m & CEFOFF_CTRL) f |= EVENTFLAG_CONTROL_DOWN;
  if (m & CEFOFF_ALT) f |= EVENTFLAG_ALT_DOWN;
  if (m & CEFOFF_REPEAT) f |= EVENTFLAG_IS_REPEAT;
  return f;
}

std::string Scheme(const std::string& url) {
  std::string s;
  for (char ch : url) {
    if (ch == ':') return s;
    s += static_cast<char>(tolower(ch));
  }
  return "";
}

struct Rect { int x, y, w, h; };
Rect Cut(Rect r, Rect in) {
  int x = std::max(r.x, in.x), y = std::max(r.y, in.y);
  return {x, y, std::min(r.x + r.w, in.x + in.w) - x, std::min(r.y + r.h, in.y + in.h) - y};
}

Gpu* g_gpu = nullptr; // when the first page asks for it

class Page;
std::map<uint32_t, CefRefPtr<Page>> g_pages;
bool g_quitting = false;
bool g_wayland = false; // else there is no display, and Chromium draws on the processor

class Page : public CefClient, public CefRenderHandler, public CefDisplayHandler, public CefLifeSpanHandler,
             public CefLoadHandler, public CefRequestHandler, public CefAudioHandler, public CefPermissionHandler,
             public CefDialogHandler, public CefJSDialogHandler, public CefContextMenuHandler, public CefDownloadHandler {
 public:
  Page(uint32_t id, int w, int h, uint32_t flags) : id_(id), w_(w), h_(h), flags_(flags) {}
  ~Page() override {
    if (shared_) munmap(shared_, shared_bytes_);
    if (audio_) munmap(audio_, sizeof *audio_);
    if (gpu_) {
      for (auto& i : images_) gpu_->Free(&i);
      gpu_->Free(&gpu_view_);
      gpu_->Free(&gpu_popup_);
    }
  }

  CefRefPtr<CefBrowser> browser;
  bool closing = false;

  bool Allowed(const std::string& url) const {
    std::string s = Scheme(url);
    return s == "http" || s == "https" || s == "data" || s == "about" || s == "blob" ||
           (s == "file" && (flags_ & CEFOFF_PAGE_FILE_URLS));
  }
  void Load(const std::string& url) {
    if (!browser) return;
    if (Allowed(url)) browser->GetMainFrame()->LoadURL(url);
    else Event(CEFOFF_LOAD_ERROR, id_, ERR_DISALLOWED_URL_SCHEME, 0, "this kind of address is not allowed: " + url);
  }
  void Resize(int w, int h) {
    if (w == w_ && h == h_) return;
    w_ = w; h_ = h;
    if (browser) browser->GetHost()->WasResized();
  }
  // pictures as Vulkan images; false: why
  bool UseGpu(const std::string& id) {
    if (!g_gpu) g_gpu = new Gpu;
    if (!g_gpu->Start(id)) return false;
    gpu_ = g_gpu;
    return true;
  }
  void GpuFailed(const std::string& why) {
    if (gpu_failed_ || closing) return;
    gpu_failed_ = true;
    Event(CEFOFF_GPU_FAILED, id_, 0, 0, why);
  }
  // a while after loading there has to be a picture, unless nobody was to see one
  void GpuCheckSoon() {
    if (!gpu_ || set_ || hidden_ || !loaded_) return;
    CefPostDelayedTask(TID_UI, base::BindOnce(&Page::GpuCheck, this, ++check_), 3000);
  }
  void GpuCheck(int check) { if (!set_ && !hidden_ && check == check_) GpuFailed("the browser delivers no GPU pictures here"); }
  void Hide(bool hidden) {
    hidden_ = hidden;
    if (browser) browser->GetHost()->WasHidden(hidden);
    GpuCheckSoon();
  }
  void GpuFree(int set, int image) {
    if (set != set_ || image < 0 || image >= CEFOFF_GPU_IMAGES) return;
    image_busy_[image] = false;
    PublishGpu();
  }
  void Ack(int buffer) {
    if (buffer != buffer_) return;
    busy_ = false;
    Publish();
  }
  void Mouse(const wire_msg& m) {
    if (!browser) return;
    CefMouseEvent e;
    e.x = m.a; e.y = m.b;
    auto host = browser->GetHost();
    if (m.type == W_MOVE) {
      e.modifiers = Mods(m.c) | buttons_;
      host->SendMouseMoveEvent(e, m.d != 0);
    } else if (m.type == W_WHEEL) {
      e.modifiers = Mods(m.e) | buttons_;
      host->SendMouseWheelEvent(e, m.c, m.d);
    } else {
      static const uint32_t flag[] = {EVENTFLAG_LEFT_MOUSE_BUTTON, EVENTFLAG_MIDDLE_MOUSE_BUTTON, EVENTFLAG_RIGHT_MOUSE_BUTTON};
      int button = std::clamp(m.c & 255, 0, 2);
      bool down = (m.c >> 8) & 1;
      if (down) buttons_ |= flag[button];
      e.modifiers = Mods(m.d) | buttons_;
      host->SendMouseClickEvent(e, static_cast<CefBrowserHost::MouseButtonType>(button), !down, (m.c >> 16) & 255);
      if (!down) buttons_ &= ~flag[button];
    }
  }
  void Key(const wire_msg& m) {
    if (!browser) return;
    CefKeyEvent e;
    e.type = m.b ? KEYEVENT_RAWKEYDOWN : KEYEVENT_KEYUP;
    e.windows_key_code = m.a;
    e.native_key_code = NativeKey(m.a);
    e.modifiers = Mods(m.c);
    browser->GetHost()->SendKeyEvent(e);
    if (m.a == 13 && m.b) Char(u'\r', e.native_key_code, e.modifiers);
  }
  void Text(const std::string& utf8) {
    if (!browser) return;
    std::u16string s = CefString(utf8).ToString16();
    for (char16_t ch : s)
      if (ch >= 0xD800 && ch < 0xE000) { // emoji and the like do not fit a key event
        browser->GetHost()->ImeCommitText(s, CefRange::InvalidRange(), 0);
        return;
      }
    for (char16_t ch : s) if (ch >= 32 && ch != 127) Char(ch, 0, 0);
  }

  // CefClient
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
  CefRefPtr<CefAudioHandler> GetAudioHandler() override { return this; }
  CefRefPtr<CefPermissionHandler> GetPermissionHandler() override { return this; }
  CefRefPtr<CefDialogHandler> GetDialogHandler() override { return this; }
  CefRefPtr<CefJSDialogHandler> GetJSDialogHandler() override { return this; }
  CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override { return this; }
  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
  bool OnProcessMessageReceived(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefProcessId,
                                CefRefPtr<CefProcessMessage> m) override {
    if (m->GetName() != "cefoff.post") return false;
    if (frame->IsMain()) Event(CEFOFF_MESSAGE, id_, 0, 0, m->GetArgumentList()->GetString(0));
    return true;
  }

  // CefRenderHandler
  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& r) override { r = CefRect(0, 0, w_, h_); }
  bool GetScreenPoint(CefRefPtr<CefBrowser>, int x, int y, int& sx, int& sy) override { sx = x; sy = y; return true; }
  bool GetScreenInfo(CefRefPtr<CefBrowser>, CefScreenInfo& s) override {
    s.device_scale_factor = 1; s.depth = 24; s.depth_per_component = 8; s.is_monochrome = false;
    s.rect = s.available_rect = CefRect(0, 0, w_, h_);
    return true;
  }
  void OnPopupShow(CefRefPtr<CefBrowser>, bool show) override {
    if (!show) {
      Dirty(popup_);
      popup_ = {};
      popup_pixels_.clear();
      if (gpu_) { gpu_->Free(&gpu_popup_); gpu_dirty_ = true; PublishGpu(); return; }
      Publish();
    }
  }
  void OnPopupSize(CefRefPtr<CefBrowser>, const CefRect& r) override {
    Dirty(popup_);
    popup_ = {r.x, r.y, r.width, r.height};
    popup_pixels_.clear();
    if (gpu_) gpu_->Free(&gpu_popup_);
  }
  void OnAcceleratedPaint(CefRefPtr<CefBrowser>, PaintElementType type, const RectList&, const CefAcceleratedPaintInfo& i) override {
    if (!gpu_ || gpu_failed_ || closing) return;
    if (i.format != CEF_COLOR_TYPE_BGRA_8888 && i.format != CEF_COLOR_TYPE_RGBA_8888) { GpuFailed("unexpected pixel format"); return; }
    GpuSource s{i.planes[0].fd, i.modifier, i.plane_count, {}, {}, i.extra.coded_size.width, i.extra.coded_size.height,
      i.format == CEF_COLOR_TYPE_BGRA_8888};
    for (int k = 0; k < std::min(i.plane_count, 4); k++) { s.stride[k] = i.planes[k].stride; s.offset[k] = i.planes[k].offset; }
    GpuImage& to = type == PET_POPUP ? gpu_popup_ : gpu_view_;
    if (to.w != s.w || to.h != s.h) gpu_->Free(&to);
    if (!gpu_->Take(s, &to)) { GpuFailed(gpu_->error); return; }
    gpu_dirty_ = true;
    PublishGpu();
  }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType type, const RectList& rects, const void* buffer, int w, int h) override {
    const uint32_t* src = static_cast<const uint32_t*>(buffer);
    size_t size = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (type == PET_POPUP) { // a drop-down list: drawn over the page in Compose
      popup_pixels_.assign(src, src + size);
      popup_.w = w; popup_.h = h;
      Dirty(popup_);
    } else if (w != view_w_ || h != view_h_) {
      view_.assign(src, src + size);
      view_w_ = w; view_h_ = h;
      dirty_ = {{0, 0, w, h}};
    } else {
      for (const auto& r : rects) {
        Rect c = Cut({r.x, r.y, r.width, r.height}, {0, 0, w, h});
        if (c.w <= 0 || c.h <= 0) continue;
        for (int y = c.y; y < c.y + c.h; y++) {
          size_t at = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(c.x);
          memcpy(&view_[at], src + at, static_cast<size_t>(c.w) * 4);
        }
        Dirty(c);
      }
    }
    Publish();
  }
  void OnVirtualKeyboardRequested(CefRefPtr<CefBrowser>, TextInputMode mode) override {
    Event(CEFOFF_TEXT_INPUT, id_, mode != CEF_TEXT_INPUT_MODE_NONE);
  }

  // CefDisplayHandler
  void OnTitleChange(CefRefPtr<CefBrowser>, const CefString& t) override { Event(CEFOFF_TITLE, id_, 0, 0, t); }
  void OnAddressChange(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> f, const CefString& url) override {
    if (f->IsMain()) Event(CEFOFF_URL, id_, 0, 0, url);
  }
  bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t level, const CefString& text, const CefString&, int) override {
    if (!(flags_ & CEFOFF_PAGE_CONSOLE)) return true;
    int n = level <= LOGSEVERITY_DEBUG ? 1 : level == LOGSEVERITY_INFO ? 2 : level == LOGSEVERITY_WARNING ? 3 : 4;
    Event(CEFOFF_CONSOLE, id_, n, 0, text);
    return true;
  }
  bool OnCursorChange(CefRefPtr<CefBrowser>, CefCursorHandle, cef_cursor_type_t type, const CefCursorInfo&) override {
    const char* name = CursorName(type);
    if (cursor_ != name) { cursor_ = name; Event(CEFOFF_CURSOR, id_, 0, 0, name); }
    return true;
  }
  void OnFullscreenModeChange(CefRefPtr<CefBrowser>, bool on) override { Event(CEFOFF_FULLSCREEN, id_, on); }

  // CefLoadHandler
  void OnLoadingStateChange(CefRefPtr<CefBrowser>, bool loading, bool back, bool forward) override {
    Event(CEFOFF_LOADING, id_, loading, (back ? 1 : 0) | (forward ? 2 : 0));
  }
  void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> f, int status) override {
    if (!f->IsMain()) return;
    Event(CEFOFF_LOADED, id_, status);
    loaded_ = true;
    GpuCheckSoon();
  }
  void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> f, ErrorCode code, const CefString& text, const CefString& url) override {
    if (f->IsMain() && code != ERR_ABORTED) Event(CEFOFF_LOAD_ERROR, id_, code, 0, text.ToString() + " " + url.ToString());
  }

  // CefLifeSpanHandler: no second windows; a link that asks for one, clicked by the user, opens here
  bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int, const CefString& url, const CefString&,
                     cef_window_open_disposition_t, bool gesture, const CefPopupFeatures&, CefWindowInfo&, CefRefPtr<CefClient>&,
                     CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override {
    std::string s = Scheme(url);
    if (gesture && (s == "http" || s == "https")) CefPostTask(TID_UI, base::BindOnce(&Page::Load, this, url.ToString()));
    return true;
  }
  void OnBeforeClose(CefRefPtr<CefBrowser>) override {
    CefRefPtr<Page> keep = this;
    browser = nullptr;
    Event(CEFOFF_CLOSED, id_);
    g_pages.erase(id_);
    if (g_quitting && g_pages.empty()) CefQuitMessageLoop();
  }

  // CefRequestHandler
  bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> r, bool, bool) override {
    return !Allowed(r->GetURL());
  }
  bool OnSelectClientCertificate(CefRefPtr<CefBrowser>, bool, const CefString&, int, const X509CertificateList&,
                                 CefRefPtr<CefSelectClientCertificateCallback> cb) override { cb->Select(nullptr); return true; }
  bool OnOpenURLFromTab(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, const CefString& url, cef_window_open_disposition_t, bool gesture) override {
    if (gesture) CefPostTask(TID_UI, base::BindOnce(&Page::Load, this, url.ToString()));
    return true;
  }
  void OnRenderProcessTerminated(CefRefPtr<CefBrowser>, TerminationStatus, int code, const CefString& text) override {
    Event(CEFOFF_PAGE_CRASHED, id_, code, 0, text);
  }

  // Nobody can answer these on a texture, and a website should not reach the player's files, camera or microphone
  bool OnRequestMediaAccessPermission(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, const CefString&, uint32_t,
                                      CefRefPtr<CefMediaAccessCallback> cb) override { cb->Cancel(); return true; }
  bool OnShowPermissionPrompt(CefRefPtr<CefBrowser>, uint64_t, const CefString&, uint32_t,
                              CefRefPtr<CefPermissionPromptCallback> cb) override {
    cb->Continue(CEF_PERMISSION_RESULT_DENY);
    return true;
  }
  bool OnFileDialog(CefRefPtr<CefBrowser>, FileDialogMode, const CefString&, const CefString&, const std::vector<CefString>&,
                    const std::vector<CefString>&, const std::vector<CefString>&, CefRefPtr<CefFileDialogCallback> cb) override {
    cb->Cancel();
    return true;
  }
  bool OnJSDialog(CefRefPtr<CefBrowser>, const CefString&, JSDialogType, const CefString&, const CefString&,
                  CefRefPtr<CefJSDialogCallback>, bool& suppress) override { suppress = true; return false; }
  bool OnBeforeUnloadDialog(CefRefPtr<CefBrowser>, const CefString&, bool, CefRefPtr<CefJSDialogCallback> cb) override {
    cb->Continue(true, "");
    return true;
  }
  void OnBeforeContextMenu(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefContextMenuParams>,
                           CefRefPtr<CefMenuModel> menu) override { menu->Clear(); }
  bool CanDownload(CefRefPtr<CefBrowser>, const CefString&, const CefString&) override { return false; }

  // CefAudioHandler (on audio threads; the ring is made before the browser)
  bool GetAudioParameters(CefRefPtr<CefBrowser>, CefAudioParameters& p) override {
    p.channel_layout = CEF_CHANNEL_LAYOUT_STEREO;
    p.sample_rate = AUDIO_RATE;
    p.frames_per_buffer = AUDIO_RATE / 100;
    return audio_ != nullptr;
  }
  void OnAudioStreamStarted(CefRefPtr<CefBrowser>, const CefAudioParameters&, int channels) override { channels_ = channels; }
  void OnAudioStreamPacket(CefRefPtr<CefBrowser>, const float** data, int frames, int64_t) override {
    if (!audio_ || channels_ < 1 || frames <= 0) return;
    uint64_t w = audio_->written, r = __atomic_load_n(&audio_->read, __ATOMIC_ACQUIRE);
    if (w - r + static_cast<uint64_t>(frames) > AUDIO_FRAMES) return; // nobody listens
    const float *left = data[0], *right = data[channels_ > 1 ? 1 : 0];
    for (int i = 0; i < frames; i++) {
      size_t k = static_cast<size_t>((w + static_cast<uint64_t>(i)) & (AUDIO_FRAMES - 1)) * 2;
      audio_->samples[k] = left[i]; audio_->samples[k + 1] = right[i];
    }
    __atomic_store_n(&audio_->written, w + static_cast<uint64_t>(frames), __ATOMIC_RELEASE);
  }
  void OnAudioStreamStopped(CefRefPtr<CefBrowser>) override {}
  void OnAudioStreamError(CefRefPtr<CefBrowser>, const CefString&) override {}

  void MakeAudio() {
    int fd;
    audio_ = static_cast<audio_ring*>(SharedMemory("cefoff-audio", sizeof *audio_, &fd));
    if (!audio_) return;
    wire_msg m{};
    m.type = W_AUDIO; m.page = id_;
    Send(m, "", fd);
  }

 private:
  void Char(char16_t ch, int native, uint32_t mods) {
    CefKeyEvent e;
    e.type = KEYEVENT_CHAR;
    e.windows_key_code = ch;
    e.native_key_code = native;
    e.character = e.unmodified_character = ch;
    e.modifiers = mods;
    browser->GetHost()->SendKeyEvent(e);
  }

  void Dirty(Rect r) {
    r = Cut(r, {0, 0, view_w_, view_h_});
    if (r.w <= 0 || r.h <= 0) return;
    for (const Rect& d : dirty_) // already covered
      if (r.x >= d.x && r.y >= d.y && r.x + r.w <= d.x + d.w && r.y + r.h <= d.y + d.h) return;
    if (dirty_.size() >= CEFOFF_MAX_RECTS) { // too many: one around all
      for (const Rect& d : dirty_) {
        int x = std::min(r.x, d.x), y = std::min(r.y, d.y);
        r = {x, y, std::max(r.x + r.w, d.x + d.w) - x, std::max(r.y + r.h, d.y + d.h) - y};
      }
      dirty_.clear();
    }
    dirty_.push_back(r);
  }

  // page + drop-down -> the shared buffer
  void Compose(Rect r) {
    bool swap = flags_ & CEFOFF_PAGE_RGBA;
    auto put = [&](Rect c, const uint32_t* src, int src_w, int ox, int oy) {
      for (int y = c.y; y < c.y + c.h; y++) {
        const uint32_t* s = src + static_cast<size_t>(y - oy) * static_cast<size_t>(src_w) + (c.x - ox);
        uint32_t* d = shared_ + static_cast<size_t>(y) * static_cast<size_t>(view_w_) + c.x;
        if (swap) for (int x = 0; x < c.w; x++) { uint32_t v = s[x]; d[x] = (v & 0xff00ff00u) | (v >> 16 & 255) | (v & 255) << 16; }
        else memcpy(d, s, static_cast<size_t>(c.w) * 4);
      }
    };
    put(r, view_.data(), view_w_, 0, 0);
    if (!popup_pixels_.empty()) {
      Rect p = Cut(r, popup_);
      if (p.w > 0 && p.h > 0) put(p, popup_pixels_.data(), popup_.w, popup_.x, popup_.y);
    }
  }

  void PublishGpu() {
    if (!gpu_dirty_ || closing || gpu_failed_ || !gpu_view_.image) return;
    if (!set_ || images_[0].w != gpu_view_.w || images_[0].h != gpu_view_.h) { // a new size gets a new set
      set_++;
      for (int i = 0; i < CEFOFF_GPU_IMAGES; i++) {
        gpu_->Free(&images_[i]);
        image_busy_[i] = false;
        int fd = gpu_->Make(&images_[i], gpu_view_.w, gpu_view_.h, true) ? gpu_->Export(images_[i]) : -1;
        if (fd < 0) { GpuFailed(gpu_->error); return; }
        wire_msg m{};
        m.type = W_GPU_IMAGE; m.page = id_; m.a = set_; m.b = i; m.c = images_[i].w; m.d = images_[i].h;
        m.e = static_cast<int32_t>(images_[i].mips);
        uint64_t bytes = images_[i].bytes;
        Send(m, std::string(reinterpret_cast<const char*>(&bytes), sizeof bytes), fd);
      }
    }
    int k = 0;
    while (k < CEFOFF_GPU_IMAGES && image_busy_[k]) k++;
    if (k == CEFOFF_GPU_IMAGES) return; // the program is behind: when it gives one back
    if (!gpu_->Compose(gpu_view_, gpu_popup_.image ? &gpu_popup_ : nullptr, popup_.x, popup_.y, images_[k])) { GpuFailed(gpu_->error); return; }
    gpu_dirty_ = false;
    image_busy_[k] = true;
    wire_msg m{};
    m.type = W_GPU_FRAME; m.page = id_; m.a = set_; m.b = k;
    Send(m);
  }

  void Publish() {
    if (dirty_.empty() || closing || !view_w_) return;
    int fd = -1;
    if (view_w_ != shared_w_ || view_h_ != shared_h_) { // a new size gets new memory, whoever still reads the old
      size_t bytes = view_.size() * 4;
      void* p = SharedMemory("cefoff-page", bytes, &fd);
      if (!p) return;
      if (shared_) munmap(shared_, shared_bytes_);
      shared_ = static_cast<uint32_t*>(p);
      shared_bytes_ = bytes; shared_w_ = view_w_; shared_h_ = view_h_;
      buffer_++;
      busy_ = false;
      dirty_ = {{0, 0, view_w_, view_h_}};
    }
    if (busy_) return;
    for (const Rect& r : dirty_) Compose(r);
    static_assert(sizeof(Rect) == sizeof(cefoff_rect));
    wire_msg m{};
    m.type = W_FRAME; m.page = id_; m.a = buffer_; m.b = view_w_; m.c = view_h_; m.d = fd >= 0;
    Send(m, std::string(reinterpret_cast<const char*>(dirty_.data()), dirty_.size() * sizeof(Rect)), fd);
    dirty_.clear();
    busy_ = true;
  }

  const uint32_t id_;
  int w_, h_;  // as asked for; frames may lag behind
  const uint32_t flags_;
  uint32_t buttons_ = 0;
  std::string cursor_ = "default";
  std::vector<uint32_t> view_, popup_pixels_;
  int view_w_ = 0, view_h_ = 0;
  Rect popup_{};
  std::vector<Rect> dirty_;
  uint32_t* shared_ = nullptr;
  size_t shared_bytes_ = 0;
  int shared_w_ = 0, shared_h_ = 0, buffer_ = 0;
  bool busy_ = false;
  audio_ring* audio_ = nullptr;
  Gpu* gpu_ = nullptr;
  GpuImage gpu_view_, gpu_popup_, images_[CEFOFF_GPU_IMAGES];
  bool image_busy_[CEFOFF_GPU_IMAGES] = {}, gpu_dirty_ = false, gpu_failed_ = false;
  int set_ = 0, check_ = 0;
  bool hidden_ = false, loaded_ = false;
  std::atomic<int> channels_{0};
  IMPLEMENT_REFCOUNTING(Page);
};

void Quit() {
  if (g_quitting) return;
  g_quitting = true;
  // should Chromium hang: end the whole group (ours alone, the library started us in one)
  std::thread([] { sleep(3); kill(getpgrp() == getpid() ? 0 : getpid(), SIGKILL); }).detach();
  if (g_pages.empty()) { CefQuitMessageLoop(); return; }
  auto pages = g_pages;
  for (auto& [id, p] : pages) { p->closing = true; if (p->browser) p->browser->GetHost()->CloseBrowser(true); }
}

void Handle(wire_msg m, std::string text) {
  if (m.type == W_QUIT) { Quit(); return; }
  if (g_quitting) return;
  if (m.type == W_OPEN) {
    uint32_t flags = static_cast<uint32_t>(m.d), background = static_cast<uint32_t>(m.e);
    CefRefPtr<Page> p = new Page(m.page, m.a, m.b, flags);
    if (flags & CEFOFF_PAGE_AUDIO) p->MakeAudio();
    CefWindowInfo wi;
    wi.SetAsWindowless(0);
    if (flags & CEFOFF_PAGE_GPU) {
      bool ok = text.size() >= 64 && g_wayland && p->UseGpu(text.substr(0, 64));
      text.erase(0, 64);
      if (ok) wi.shared_texture_enabled = true;
      else p->GpuFailed(!g_wayland ? "no Wayland session" : g_gpu ? g_gpu->error : "bad request");
    }
    CefBrowserSettings bs;
    bs.windowless_frame_rate = m.c;
    bs.background_color = flags & CEFOFF_PAGE_TRANSPARENT ? 0 : background | 0xff000000u;
    g_pages[m.page] = p;
    bool ok = p->Allowed(text);
    p->browser = CefBrowserHost::CreateBrowserSync(wi, p, ok ? text : "about:blank", bs, nullptr, nullptr);
    if (!p->browser) { g_pages.erase(m.page); Event(CEFOFF_CLOSED, m.page); return; }
    if (!(flags & CEFOFF_PAGE_AUDIO)) p->browser->GetHost()->SetAudioMuted(true);
    if (!ok) p->Load(text); // says why not
    return;
  }
  auto it = g_pages.find(m.page);
  if (it == g_pages.end() || !it->second->browser) return;
  CefRefPtr<Page> p = it->second;
  auto b = p->browser;
  auto h = b->GetHost();
  switch (m.type) {
    case W_CLOSE: p->closing = true; h->CloseBrowser(true); break;
    case W_LOAD: p->Load(text); break;
    case W_RESIZE: p->Resize(m.a, m.b); break;
    case W_FPS: h->SetWindowlessFrameRate(m.a); break;
    case W_HIDE: p->Hide(m.a != 0); break;
    case W_NAV: if (m.a == 0) b->GoBack(); else if (m.a == 1) b->GoForward(); else if (m.a == 2) b->Reload(); else b->StopLoad(); break;
    case W_ZOOM: h->SetZoomLevel(std::log(m.a / 1000.0) / std::log(1.2)); break;
    case W_JS: b->GetMainFrame()->ExecuteJavaScript(text, "", 0); break;
    case W_ACK: p->Ack(m.a); break;
    case W_GPU_FREE: p->GpuFree(m.a, m.b); break;
    case W_FOCUS: h->SetFocus(m.a != 0); break;
    case W_MOVE: case W_BUTTON: case W_WHEEL: p->Mouse(m); break;
    case W_KEY: p->Key(m); break;
    case W_TEXT: p->Text(text); break;
  }
}

bool ReadAll(char* p, size_t n) {
  while (n) {
    ssize_t r = read(WIRE_FD, p, n);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    p += r; n -= static_cast<size_t>(r);
  }
  return true;
}

void Reader() {
  wire_msg m;
  while (ReadAll(reinterpret_cast<char*>(&m), sizeof m) && m.len <= WIRE_MAX) {
    std::string text(m.len, 0);
    if (!ReadAll(text.data(), m.len)) break;
    CefPostTask(TID_UI, base::BindOnce(&Handle, m, text));
  }
  CefPostTask(TID_UI, base::BindOnce(&Quit)); // the program ended, however it did
}

// window.cefoff.post(string)
class Post : public CefV8Handler {
 public:
  bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args, CefRefPtr<CefV8Value>&, CefString& error) override {
    if (args.size() != 1 || !args[0]->IsString()) { error = "cefoff.post takes one string"; return true; }
    auto m = CefProcessMessage::Create("cefoff.post");
    m->GetArgumentList()->SetString(0, args[0]->GetStringValue());
    CefV8Context::GetCurrentContext()->GetFrame()->SendProcessMessage(PID_BROWSER, m);
    return true;
  }
  IMPLEMENT_REFCOUNTING(Post);
};

bool HaveWayland() { // Chromium ends if it cannot connect
  const char *name = getenv("WAYLAND_DISPLAY"), *run = getenv("XDG_RUNTIME_DIR");
  std::string path = name && *name ? name : "";
  if (path.empty() || (path[0] != '/' && !run)) return false;
  if (path[0] != '/') path = std::string(run) + "/" + path;
  sockaddr_un a{};
  if (path.size() >= sizeof a.sun_path) return false;
  a.sun_family = AF_UNIX;
  memcpy(a.sun_path, path.c_str(), path.size() + 1);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  bool ok = fd >= 0 && !connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
  if (fd >= 0) close(fd);
  return ok;
}

class App : public CefApp, public CefBrowserProcessHandler, public CefRenderProcessHandler {
 public:
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  CefRefPtr<CefRenderProcessHandler> GetRenderProcessHandler() override { return this; }
  void OnBeforeCommandLineProcessing(const CefString& type, CefRefPtr<CefCommandLine> cl) override {
    if (!type.empty()) return;
    cl->AppendSwitchWithValue("password-store", "basic"); // not KWallet or the GNOME keyring
    cl->AppendSwitch("disable-background-networking");
    cl->AppendSwitch("disable-component-update");
    cl->AppendSwitch("no-first-run");
    if (!cl->HasSwitch("autoplay-policy")) cl->AppendSwitchWithValue("autoplay-policy", "no-user-gesture-required");
    if (!cl->HasSwitch("ozone-platform")) {
      g_wayland = HaveWayland();
      cl->AppendSwitchWithValue("ozone-platform", g_wayland ? "wayland" : "headless");
      if (!g_wayland) cl->AppendSwitch("disable-gpu"); // it would try, fail three times and say so at length
    } else g_wayland = cl->GetSwitchValue("ozone-platform") == "wayland";
  }
  void OnContextInitialized() override {
    std::thread(Reader).detach();
    Event(CEFOFF_READY, 0);
  }
  void OnContextCreated(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefRefPtr<CefV8Context> ctx) override {
    if (!frame->IsMain()) return;
    auto o = CefV8Value::CreateObject(nullptr, nullptr);
    o->SetValue("post", CefV8Value::CreateFunction("post", new Post), V8_PROPERTY_ATTRIBUTE_READONLY);
    ctx->GetGlobal()->SetValue("cefoff", o, V8_PROPERTY_ATTRIBUTE_DONTENUM);
  }
  IMPLEMENT_REFCOUNTING(App);
};

// Chromium wants a folder of its own per running browser, even when nothing is kept. Each has a lock file next to it that
// the system releases when we end, however that happens; folders whose lock is free are left over.
int g_lock = -1;
int Lock(const fs::path& file) {
  int fd = open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB)) { close(fd); fd = -1; }
  return fd;
}
fs::path TemporaryProfile() {
  const char *cache = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
  fs::path root = cache && *cache == '/' ? fs::path(cache) : fs::path(home && *home ? home : "/nonexistent") / ".cache";
  root /= "cef-offscreen";
  std::error_code ec;
  fs::create_directories(root, ec);
  // one at a time, or another start could take the lock file we just made for a left over one
  int all = open((root / "start").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (all < 0 || flock(all, LOCK_EX)) return {};
  for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    if (it->path().extension() != ".lock") continue;
    int fd = Lock(it->path());
    if (fd < 0) continue;
    std::error_code ignore;
    fs::path dir = it->path();
    fs::remove_all(dir.replace_extension(), ignore);
    if (!ignore) fs::remove(it->path(), ignore);
    close(fd);
  }
  fs::path dir = root / ("run-" + std::to_string(getpid()));
  g_lock = Lock(dir.string() + ".lock");
  close(all);
  if (g_lock < 0 || (fs::create_directory(dir, ec), ec)) return {};
  return dir;
}

bool HaveSandbox() { // Chromium would abort without a word the program could show
  pid_t p = fork();
  if (p == 0) _exit(unshare(CLONE_NEWUSER | CLONE_NEWPID) ? 1 : 0);
  int status = 1;
  while (p > 0 && waitpid(p, &status, 0) < 0 && errno == EINTR) {}
  return p > 0 && status == 0;
}

}  // namespace

int main(int argc, char* argv[]) {
  bool child = false, sandbox = true;
  int wire = 0;
  std::string dir, profile;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a.rfind("--type=", 0) == 0) child = true;
    else if (a == "--no-sandbox") sandbox = false;
    else if (a.rfind("--cefoff-wire=", 0) == 0) wire = atoi(a.c_str() + 14);
    else if (a.rfind("--cefoff-dir=", 0) == 0) dir = a.substr(13);
    else if (a.rfind("--cefoff-profile=", 0) == 0) profile = a.substr(17);
  }
  if (!child) {
    if (wire != WIRE_VERSION || dir.empty()) return 5;
    close_range(WIRE_FD + 1, ~0u, 0); // what the program had open is not ours (a pipe held open would never end)
    fcntl(WIRE_FD, F_SETFD, FD_CLOEXEC);
    if (sandbox && !HaveSandbox()) return 3;
  }

  CefMainArgs args(argc, argv);
  CefRefPtr<App> app(new App);
  int code = CefExecuteProcess(args, app, nullptr);
  if (code >= 0) return code;

  bool temporary = profile.empty();
  fs::path root = profile;
  if (temporary) root = TemporaryProfile();
  else {
    std::error_code ec;
    root = fs::absolute(root, ec);
    fs::create_directories(root, ec);
    g_lock = Lock(root / "cefoff.lock");
    if (g_lock < 0) return 4;
  }
  if (root.empty()) return 4;

  CefSettings s;
  s.no_sandbox = !sandbox;
  s.windowless_rendering_enabled = true;
  s.log_severity = LOGSEVERITY_ERROR;
  CefString(&s.root_cache_path) = root.string();
  if (!temporary) CefString(&s.cache_path) = (root / "profile").string();
  CefString(&s.log_file) = (root / "cef.log").string();
  CefString(&s.resources_dir_path) = dir;
  CefString(&s.locales_dir_path) = dir + "/locales";
  std::thread writer(Writer);
  int result = 6;
  if (CefInitialize(args, s, app, nullptr)) {
    CefRunMessageLoop();
    CefShutdown();
    result = 0;
  }
  { std::lock_guard<std::mutex> lock(g_out_lock); g_out_done = true; }
  g_out_wake.notify_one();
  shutdown(WIRE_FD, SHUT_RD);
  if (temporary) {
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::remove(root.string() + ".lock", ec);
  }
  if (result) { writer.detach(); _exit(result); }
  writer.join();
  _exit(0);
}
