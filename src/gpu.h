// GPU frames: CEF hands every frame over as a dmabuf that is only good during the call. It is copied, on the GPU, into images of
// ours that the program has imported into its own Vulkan device (cefoff_gpu_frame). A frame is announced when its copy is
// done, and an image is written again only after the program gave it back, so no semaphores cross the process border.
// UI thread only.
#ifndef CEFOFF_GPU_H
#define CEFOFF_GPU_H
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "cefoff.h"

struct GpuImage {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkDeviceSize bytes = 0;
  int w = 0, h = 0;
  uint32_t mips = 1;
};

struct GpuSource { int fd; uint64_t modifier; int planes; uint32_t stride[4]; uint64_t offset[4]; int w, h; bool bgra; };

class Gpu {
 public:
  std::string error;
  ~Gpu() {
    if (!device_) { if (instance_) vkDestroyInstance(instance_, nullptr); return; }
    vkDeviceWaitIdle(device_);
    vkDestroyFence(device_, fence_, nullptr);
    vkDestroyCommandPool(device_, pool_, nullptr);
    vkDestroyDevice(device_, nullptr);
    vkDestroyInstance(instance_, nullptr);
  }

  // id: the program's deviceUUID and driverUUID, 64 hex digits. Memory can only be shared within one device and driver.
  bool Start(const std::string& id) {
    if (ready_) return id == id_ || Fail("two different graphics cards");
    if (instance_) return false; // failed before, and error says how
    id_ = id;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app;
    if (!Ok(vkCreateInstance(&ic, nullptr, &instance_), "vkCreateInstance")) return false;
    VkPhysicalDevice all[16];
    uint32_t n = 16;
    vkEnumeratePhysicalDevices(instance_, &n, all);
    for (uint32_t i = 0; i < n && !physical_; i++) {
      VkPhysicalDeviceIDProperties ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ids};
      vkGetPhysicalDeviceProperties2(all[i], &p);
      if (p.properties.apiVersion >= VK_API_VERSION_1_1 && Hex(ids.deviceUUID) + Hex(ids.driverUUID) == id) physical_ = all[i];
    }
    if (!physical_) return Fail("the program's graphics card was not found");
    VkQueueFamilyProperties families[16];
    n = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &n, families);
    for (family_ = 0; family_ < n && !(families[family_].queueFlags & VK_QUEUE_GRAPHICS_BIT); family_++) {}
    if (family_ == n) return Fail("no graphics queue");
    float priority = 1;
    VkDeviceQueueCreateInfo qc{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qc.queueFamilyIndex = family_; qc.queueCount = 1; qc.pQueuePriorities = &priority;
    const char* extensions[] = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier",
      "VK_KHR_image_format_list", "VK_EXT_queue_family_foreign"};
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dc.queueCreateInfoCount = 1; dc.pQueueCreateInfos = &qc;
    dc.enabledExtensionCount = 5; dc.ppEnabledExtensionNames = extensions;
    VkDevice d = VK_NULL_HANDLE;
    if (!Ok(vkCreateDevice(physical_, &dc, nullptr, &d), "vkCreateDevice")) return false;
    device_ = d;
    vkGetDeviceQueue(device_, family_, 0, &queue_);
    get_fd_ = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(device_, "vkGetMemoryFdKHR"));
    fd_properties_ = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(device_, "vkGetMemoryFdPropertiesKHR"));
    VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pc.queueFamilyIndex = family_;
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!Ok(vkCreateCommandPool(device_, &pc, nullptr, &pool_), "vkCreateCommandPool") ||
        !Ok(vkCreateFence(device_, &fc, nullptr, &fence_), "vkCreateFence")) return false;
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ca.commandPool = pool_; ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ca.commandBufferCount = 1;
    ready_ = Ok(vkAllocateCommandBuffers(device_, &ca, &commands_), "vkAllocateCommandBuffers");
    return ready_;
  }

  // The program imports these with the same VkImageCreateInfo: see cefoff_gpu_frame in cefoff.h before changing anything here
  bool Make(GpuImage* g, int w, int h, bool shared) {
    *g = {};
    g->w = w; g->h = h;
    if (shared) for (int s = std::max(w, h); s > 1; s >>= 1) g->mips++;
    VkExternalMemoryImageCreateInfo ei{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ei.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkImageCreateInfo ic = Info(w, h, VK_FORMAT_B8G8R8A8_SRGB);
    ic.pNext = shared ? &ei : nullptr;
    ic.mipLevels = g->mips;
    ic.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (shared ? VK_IMAGE_USAGE_SAMPLED_BIT : 0);
    if (!Ok(vkCreateImage(device_, &ic, nullptr, &g->image), "vkCreateImage")) return false;
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(device_, g->image, &need);
    VkMemoryDedicatedAllocateInfo de{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    de.image = g->image;
    VkExportMemoryAllocateInfo ex{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &de};
    ex.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, shared ? static_cast<void*>(&ex) : &de};
    ai.allocationSize = g->bytes = need.size;
    ai.memoryTypeIndex = Memory(need.memoryTypeBits);
    if (!Ok(vkAllocateMemory(device_, &ai, nullptr, &g->memory), "vkAllocateMemory") ||
        !Ok(vkBindImageMemory(device_, g->image, g->memory, 0), "vkBindImageMemory")) { Free(g); return false; }
    return true;
  }
  void Free(GpuImage* g) { // nothing of ours is in flight between calls; the program's import keeps its memory alive
    if (stuck_) { *g = {}; return; }
    if (g->image) vkDestroyImage(device_, g->image, nullptr);
    if (g->memory) vkFreeMemory(device_, g->memory, nullptr);
    *g = {};
  }
  int Export(const GpuImage& g) {
    VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    info.memory = g.memory; info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    int fd = -1;
    return Ok(get_fd_(device_, &info, &fd), "vkGetMemoryFdKHR") ? fd : -1;
  }

  // CEF's buffer -> our copy of it
  bool Take(const GpuSource& s, GpuImage* to) {
    if (!to->image && !Make(to, s.w, s.h, false)) return false;
    if (s.planes < 1 || s.planes > 4) return Fail("unexpected buffer layout");
    VkSubresourceLayout layout[4] = {};
    for (int i = 0; i < s.planes; i++) { layout[i].offset = s.offset[i]; layout[i].rowPitch = s.stride[i]; }
    VkImageDrmFormatModifierExplicitCreateInfoEXT mi{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    mi.drmFormatModifier = s.modifier; mi.drmFormatModifierPlaneCount = static_cast<uint32_t>(s.planes); mi.pPlaneLayouts = layout;
    VkExternalMemoryImageCreateInfo ei{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &mi};
    ei.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageCreateInfo ic = Info(s.w, s.h, s.bgra ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB);
    ic.pNext = &ei;
    ic.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ic.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    GpuImage from;
    from.w = s.w; from.h = s.h;
    bool ok = false;
    int fd = -1;
    do {
      if (!Ok(vkCreateImage(device_, &ic, nullptr, &from.image), "importing CEF's image")) break;
      VkMemoryRequirements need;
      vkGetImageMemoryRequirements(device_, from.image, &need);
      VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
      if (!Ok(fd_properties_(device_, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, s.fd, &fp), "vkGetMemoryFdPropertiesKHR")) break;
      if (!(need.memoryTypeBits & fp.memoryTypeBits)) { Fail("CEF's buffer is in memory this device cannot use"); break; }
      if ((fd = dup(s.fd)) < 0) { Fail("out of file descriptors"); break; }
      VkMemoryDedicatedAllocateInfo de{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
      de.image = from.image;
      VkImportMemoryFdInfoKHR im{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &de};
      im.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT; im.fd = fd;
      VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &im};
      ai.allocationSize = need.size;
      ai.memoryTypeIndex = static_cast<uint32_t>(__builtin_ctz(need.memoryTypeBits & fp.memoryTypeBits));
      if (!Ok(vkAllocateMemory(device_, &ai, nullptr, &from.memory), "importing CEF's memory")) break;
      fd = -1; // Vulkan's now
      if (!Ok(vkBindImageMemory(device_, from.image, from.memory, 0), "vkBindImageMemory") || !Begin()) break;
      Barrier(from.image, 0, 1, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT,
        VK_QUEUE_FAMILY_FOREIGN_EXT, family_);
      Barrier(to->image, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
      Blit(from, 0, {0, 0, s.w, s.h}, *to, 0, {0, 0, to->w, to->h}, VK_FILTER_NEAREST); // also puts R and B in our order
      Barrier(to->image, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
      ok = Run();
    } while (false);
    if (fd >= 0) close(fd);
    Free(&from);
    return ok;
  }

  // page + drop-down -> an image the program sees, with its smaller sizes (mipmaps)
  bool Compose(const GpuImage& view, const GpuImage* popup, int px, int py, const GpuImage& to) {
    if (!Begin()) return false;
    Barrier(to.image, 0, to.mips, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    Blit(view, 0, {0, 0, view.w, view.h}, to, 0, {0, 0, to.w, to.h}, VK_FILTER_NEAREST);
    if (popup) {
      int x = std::max(px, 0), y = std::max(py, 0), r = std::min(px + popup->w, to.w), b = std::min(py + popup->h, to.h);
      if (r > x && b > y) {
        Barrier(to.image, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        Blit(*popup, 0, {x - px, y - py, r - px, b - py}, to, 0, {x, y, r, b}, VK_FILTER_NEAREST);
      }
    }
    for (uint32_t i = 1; i < to.mips; i++) {
      Barrier(to.image, i - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
      Blit(to, i - 1, {0, 0, std::max(to.w >> (i - 1), 1), std::max(to.h >> (i - 1), 1)}, to, i, {0, 0, std::max(to.w >> i, 1), std::max(to.h >> i, 1)}, VK_FILTER_LINEAR);
    }
    // hand it over: the program takes it with the matching barrier
    if (to.mips > 1) Barrier(to.image, 0, to.mips - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, 0, family_, VK_QUEUE_FAMILY_EXTERNAL);
    Barrier(to.image, to.mips - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, 0, family_, VK_QUEUE_FAMILY_EXTERNAL);
    return Run();
  }

 private:
  struct Box { int x0, y0, x1, y1; };
  static std::string Hex(const uint8_t* p) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    for (int i = 0; i < 16; i++) { s += digits[p[i] >> 4]; s += digits[p[i] & 15]; }
    return s;
  }
  bool Fail(const std::string& why) { error = why; return false; }
  bool Ok(VkResult r, const char* what) { return r == VK_SUCCESS || Fail(std::string(what) + ": Vulkan error " + std::to_string(r)); }
  static VkImageCreateInfo Info(int w, int h, VkFormat format) {
    VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ic.imageType = VK_IMAGE_TYPE_2D; ic.format = format;
    ic.extent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
    ic.mipLevels = ic.arrayLayers = 1; ic.samples = VK_SAMPLE_COUNT_1_BIT; ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    return ic;
  }
  uint32_t Memory(uint32_t bits) {
    VkPhysicalDeviceMemoryProperties m;
    vkGetPhysicalDeviceMemoryProperties(physical_, &m);
    for (uint32_t i = 0; i < m.memoryTypeCount; i++)
      if ((bits >> i & 1) && (m.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
    return static_cast<uint32_t>(__builtin_ctz(bits));
  }
  bool Begin() {
    if (stuck_) return Fail("the graphics card hangs");
    VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return Ok(vkBeginCommandBuffer(commands_, &b), "vkBeginCommandBuffer");
  }
  bool Run() { // and wait: well under a millisecond, and CEF wants its buffer back
    VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    s.commandBufferCount = 1; s.pCommandBuffers = &commands_;
    if (!Ok(vkEndCommandBuffer(commands_), "vkEndCommandBuffer") || !Ok(vkQueueSubmit(queue_, 1, &s, fence_), "vkQueueSubmit")) return false;
    if (Ok(vkWaitForFences(device_, 1, &fence_, VK_TRUE, 2000000000), "waiting for the graphics card") &&
        Ok(vkResetFences(device_, 1, &fence_), "vkResetFences")) return true;
    ready_ = false; // it hangs: nothing may be reused or freed any more
    stuck_ = true;
    return false;
  }
  void Barrier(VkImage image, uint32_t level, uint32_t levels, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
               uint32_t old_owner = VK_QUEUE_FAMILY_IGNORED, uint32_t new_owner = VK_QUEUE_FAMILY_IGNORED) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src; b.dstAccessMask = dst; b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = old_owner; b.dstQueueFamilyIndex = new_owner;
    b.image = image; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, levels, 0, 1};
    vkCmdPipelineBarrier(commands_, VK_PIPELINE_STAGE_TRANSFER_BIT, dst ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
      0, 0, nullptr, 0, nullptr, 1, &b);
  }
  void Blit(const GpuImage& from, uint32_t from_level, Box a, const GpuImage& to, uint32_t to_level, Box b, VkFilter filter) {
    VkImageBlit r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, from_level, 0, 1}; r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, to_level, 0, 1};
    r.srcOffsets[0] = {a.x0, a.y0, 0}; r.srcOffsets[1] = {a.x1, a.y1, 1};
    r.dstOffsets[0] = {b.x0, b.y0, 0}; r.dstOffsets[1] = {b.x1, b.y1, 1};
    vkCmdBlitImage(commands_, from.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r, filter);
  }

  std::string id_;
  bool ready_ = false, stuck_ = false;
  VkInstance instance_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  uint32_t family_ = 0;
  VkCommandPool pool_ = VK_NULL_HANDLE;
  VkCommandBuffer commands_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;
  PFN_vkGetMemoryFdKHR get_fd_ = nullptr;
  PFN_vkGetMemoryFdPropertiesKHR fd_properties_ = nullptr;
};
#endif
