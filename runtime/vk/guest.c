// The game's Vulkan: what main imports from the console's driver (subsdk4, vulkan.nss), on the host's.
//
// Guest addresses are host addresses and Vulkan's structures have the same layout on both, so most functions go
// straight through (PASS); allocation callbacks are the game's own code, and left out. What differs:
//   - the instance, device and queue are device.c's (the window's), handed out when the game creates its own;
//   - the console's window surface (VK_NN_vi_surface) and swapchain: ordinary images here. Presenting one draws it into
//     the window's image, the menus on top, and paces the game to the console's 60 Hz.
// LARECOMP_VK_TRACE=1 logs what the game creates (each kind once), =2 every call.
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "../hle.h"
#include "../hle/picture.h"
#include "../hle/skip.h"
#include "../settings.h"
#include "../ui/menu.h"
#include "../log.h"
#include "../platform.h"
#include "guest.h"
#include "tape.h"
#include "renderer.h"
#include "vk.h"

typedef uint64_t (*Fn8)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

int vk_trace_level(void) {
    static int t = -1;
    if (t < 0) t = getenv("LARECOMP_VK_TRACE") ? atoi(getenv("LARECOMP_VK_TRACE")) : 0;
    return t;
}

static void *host_proc(const char *name) {
    void *p = (void *)vkGetDeviceProcAddr(g_vk.dev, name);
    if (!p) p = (void *)vkGetInstanceProcAddr(g_vk.inst, name);
    if (!p) FATAL("the GPU driver has no %s\n", name);
    return p;
}

// alloc: the argument holding the allocation callbacks, -1 none
#define PASS(name, alloc)                                                                                  \
    HLE_FUNC(#name, g_##name) {                                                                            \
        static Fn8 p;                                                                                      \
        if (!p) p = (Fn8)host_proc(#name);                                                                 \
        if ((alloc) >= 0) c->x[(alloc) >= 0 ? (alloc) : 0] = 0;                                            \
        if (vk_trace_level() > 1) LOG("[gvk] " #name "\n");                                                   \
        c->x[0] = p(c->x[0], c->x[1], c->x[2], c->x[3], c->x[4], c->x[5], c->x[6], c->x[7]);               \
    }

#define A(type, i) ((type)(uintptr_t)c->x[i])

// ================================================================== instance and device
GUEST_VK("vkGetInstanceProcAddr", g_vkGetInstanceProcAddr) {
    const char *name = A(const char *, 1);
    HostFn impl = name ? hle_lookup_impl(name) : NULL;
    LOG("[gvk] vkGetInstanceProcAddr %s%s\n", name ? name : "(null)", impl ? "" : ": not here");
    c->x[0] = impl ? hle_register(name, impl) : 0;
}
GUEST_VK("vkGetDeviceProcAddr", g_vkGetDeviceProcAddr) { g_vkGetInstanceProcAddr_do(c); }

GUEST_VK("vkEnumerateInstanceVersion", g_vkEnumerateInstanceVersion) {
    *A(uint32_t *, 0) = g_vk.api;
    c->x[0] = VK_SUCCESS;
}

static void log_names(const char *what, uint32_t n, const char *const *names) {
    for (uint32_t i = 0; i < n; i++) LOG("[gvk] %s %s\n", what, names[i]);
}

GUEST_VK("vkCreateInstance", g_vkCreateInstance) {
    const VkInstanceCreateInfo *ci = A(const VkInstanceCreateInfo *, 0);
    const VkApplicationInfo *ai = ci->pApplicationInfo;
    if (ai) LOG("[gvk] instance for \"%s\" / \"%s\", api %u.%u\n", ai->pApplicationName ? ai->pApplicationName : "",
                ai->pEngineName ? ai->pEngineName : "", VK_API_VERSION_MAJOR(ai->apiVersion), VK_API_VERSION_MINOR(ai->apiVersion));
    log_names("instance layer", ci->enabledLayerCount, ci->ppEnabledLayerNames);
    log_names("instance extension", ci->enabledExtensionCount, ci->ppEnabledExtensionNames);
    extern void backend_init(void);
    backend_init();  // (the window and device are up)
    *A(VkInstance *, 2) = g_vk.inst;
    c->x[0] = VK_SUCCESS;
}
GUEST_VK("vkDestroyInstance", g_vkDestroyInstance) { (void)c; }

GUEST_VK("vkEnumeratePhysicalDevices", g_vkEnumeratePhysicalDevices) {
    uint32_t *n = A(uint32_t *, 1);
    VkPhysicalDevice *out = A(VkPhysicalDevice *, 2);
    if (out && *n) out[0] = g_vk.phys;
    *n = 1;
    c->x[0] = VK_SUCCESS;
}
GUEST_VK("vkGetPhysicalDeviceProperties", g_vkGetPhysicalDeviceProperties) { *A(VkPhysicalDeviceProperties *, 1) = g_vk.props; }
GUEST_VK("vkGetPhysicalDeviceFeatures", g_vkGetPhysicalDeviceFeatures) { *A(VkPhysicalDeviceFeatures *, 1) = g_vk.features; }
GUEST_VK("vkGetPhysicalDeviceMemoryProperties", g_vkGetPhysicalDeviceMemoryProperties) {
    *A(VkPhysicalDeviceMemoryProperties *, 1) = g_vk.mem;
    static int once;
    if (once++) return;
    for (uint32_t i = 0; i < g_vk.mem.memoryTypeCount; i++)
        LOG("[vk] memory type %u: flags %#x, heap %u (%llu MB)\n", i, g_vk.mem.memoryTypes[i].propertyFlags, g_vk.mem.memoryTypes[i].heapIndex,
            (unsigned long long)(g_vk.mem.memoryHeaps[g_vk.mem.memoryTypes[i].heapIndex].size >> 20));
}
// One queue family: ours (device.c pick_device: graphics, compute and the window)
GUEST_VK("vkGetPhysicalDeviceQueueFamilyProperties", g_vkGetPhysicalDeviceQueueFamilyProperties) {
    uint32_t *n = A(uint32_t *, 1);
    VkQueueFamilyProperties *out = A(VkQueueFamilyProperties *, 2);
    if (out && *n) {
        VkQueueFamilyProperties q[16];
        uint32_t nq = 16;
        vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, q);
        out[0] = q[g_vk.qfam];
        out[0].queueCount = 1;
    }
    *n = 1;
}

GUEST_VK("vkCreateDevice", g_vkCreateDevice) {
    const VkDeviceCreateInfo *ci = A(const VkDeviceCreateInfo *, 1);
    log_names("device extension", ci->enabledExtensionCount, ci->ppEnabledExtensionNames);
    for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) LOG("[gvk] device: structure %d\n", s->sType);
    if (ci->pEnabledFeatures) {
        const VkBool32 *want = (const VkBool32 *)ci->pEnabledFeatures, *have = (const VkBool32 *)&g_vk.features;
        for (size_t i = 0; i < sizeof(VkPhysicalDeviceFeatures) / 4; i++)
            if (want[i] && !have[i]) LOG("[gvk] device: feature %zu wanted, this GPU doesn't have it\n", i);
    }
    *A(VkDevice *, 3) = g_vk.dev;
    c->x[0] = VK_SUCCESS;
}
GUEST_VK("vkDestroyDevice", g_vkDestroyDevice) { (void)c; }
GUEST_VK("vkGetDeviceQueue", g_vkGetDeviceQueue) { *A(VkQueue *, 3) = g_vk.queue; }

GUEST_VK("vkCreateCommandPool", g_vkCreateCommandPool) {
    VkCommandPoolCreateInfo ci = *A(const VkCommandPoolCreateInfo *, 1);
    ci.queueFamilyIndex = g_vk.qfam;
    c->x[0] = (uint32_t)vkCreateCommandPool(g_vk.dev, &ci, NULL, A(VkCommandPool *, 3));
}
PASS(vkDestroyCommandPool, 2)

// ================================================================== queue
GUEST_VK("vkQueueSubmit", g_vkQueueSubmit) {
    uint64_t t0 = plat_now_ns();
    if (tape_on()) tape_submit(A(uint32_t, 1), A(const VkSubmitInfo *, 2));
    vk_queue_lock();
    vk_guest_images_ready();
    VkResult r = vkQueueSubmit(g_vk.queue, A(uint32_t, 1), A(const VkSubmitInfo *, 2), A(VkFence, 3));
    vk_queue_unlock();
    if (g_timeline) timeline_note("submit, fence", c->x[3], t0);
    if (r == VK_ERROR_DEVICE_LOST) { vk_device_fault_report(); FATAL("vkQueueSubmit: the GPU device was lost\n"); }
    if (r != VK_SUCCESS) LOG("[gvk] vkQueueSubmit: %d\n", r);
    c->x[0] = (uint32_t)r;
}
GUEST_VK("vkWaitForFences", g_vkWaitForFences) {
    extern __thread uint64_t g_blocked_ns;
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = vkWaitForFences(g_vk.dev, A(uint32_t, 1), A(const VkFence *, 2), A(VkBool32, 3), c->x[4]);
    g_blocked_ns += SDL_GetTicksNS() - t0;
    if (g_timeline) timeline_note("wait for fence", (uint64_t)*A(const VkFence *, 2), plat_now_ns() - (SDL_GetTicksNS() - t0));
    if (r == VK_ERROR_DEVICE_LOST) { vk_device_fault_report(); FATAL("vkWaitForFences: the GPU device was lost\n"); }
    c->x[0] = (uint32_t)r;
}
PASS(vkCreateFence, 2)
PASS(vkDestroyFence, 2)
PASS(vkResetFences, -1)
PASS(vkGetFenceStatus, -1)
PASS(vkCreateSemaphore, 2)
PASS(vkDestroySemaphore, 2)

// ================================================================== memory, buffers, images
// (freed blocks aren't taken off: what the game ever took)
static _Atomic uint64_t mem_bytes;
static _Atomic uint32_t mem_count;

// The host's memory in its cached kind: the frames in between read the game's matrices and particles back (between.c), at a
// tenth of the speed from the other kind
static uint32_t cached_type(uint32_t type) {
    static uint32_t allowed;
    if (type >= g_vk.mem.memoryTypeCount) return type;
    VkMemoryPropertyFlags f = g_vk.mem.memoryTypes[type].propertyFlags;
    if ((f & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) != VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        return type;
    if (!allowed) {  // (what any of the game's buffers may be bound to)
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 65536, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                 .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                          VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VkBuffer b;
        VkMemoryRequirements mr;
        VK_CHECK(vkCreateBuffer(g_vk.dev, &bi, NULL, &b));
        vkGetBufferMemoryRequirements(g_vk.dev, b, &mr);
        vkDestroyBuffer(g_vk.dev, b, NULL);
        allowed = mr.memoryTypeBits | 1u << 31;
    }
    for (uint32_t i = 0; i < g_vk.mem.memoryTypeCount; i++)
        if ((allowed >> i & 1) && g_vk.mem.memoryTypes[i].propertyFlags == (f | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) return i;
    return type;
}

GUEST_VK("vkAllocateMemory", g_vkAllocateMemory) {
    const VkMemoryAllocateInfo *ai = A(const VkMemoryAllocateInfo *, 1);
    if (vk_trace_level()) {
        LOG("[gvk] memory: %llu KB of type %u (flags %#x)\n", (unsigned long long)(ai->allocationSize >> 10), ai->memoryTypeIndex,
            ai->memoryTypeIndex < g_vk.mem.memoryTypeCount ? g_vk.mem.memoryTypes[ai->memoryTypeIndex].propertyFlags : 0);
        for (const VkBaseInStructure *s = ai->pNext; s; s = s->pNext) LOG("[gvk]   structure %d\n", s->sType);
    }
    VkMemoryAllocateInfo mi = *ai;
    mi.memoryTypeIndex = cached_type(mi.memoryTypeIndex);
    VkResult r = vkAllocateMemory(g_vk.dev, &mi, NULL, A(VkDeviceMemory *, 3));
    if (r == VK_SUCCESS) mem_bytes += ai->allocationSize, mem_count++;
    else LOG("[gvk] no memory: %llu MB of type %u (error %d), %llu MB in %u blocks so far\n", (unsigned long long)(ai->allocationSize >> 20),
             ai->memoryTypeIndex, r, (unsigned long long)(mem_bytes >> 20), mem_count);
    c->x[0] = (uint32_t)r;
}
GUEST_VK("vkFreeMemory", g_vkFreeMemory) {
    VkDeviceMemory m = A(VkDeviceMemory, 1);
    if (m) free(vk_guest_take((uint64_t)m));
    vkFreeMemory(g_vk.dev, m, NULL);
}
// (where the game's buffers are in our memory: tape.c reads their matrices)
GUEST_VK("vkMapMemory", g_vkMapMemory) {
    VkResult r = vkMapMemory(g_vk.dev, A(VkDeviceMemory, 1), c->x[2], c->x[3], A(uint32_t, 4), A(void **, 5));
    if (r == VK_SUCCESS) {
        GuestMem *m = vk_guest_get((uint64_t)A(VkDeviceMemory, 1));
        if (!m) vk_guest_put((uint64_t)A(VkDeviceMemory, 1), m = calloc(1, sizeof *m));
        m->ptr = *A(uint8_t **, 5), m->at = c->x[2];
    }
    c->x[0] = (uint32_t)r;
}
GUEST_VK("vkUnmapMemory", g_vkUnmapMemory) {
    GuestMem *m = vk_guest_get((uint64_t)A(VkDeviceMemory, 1));
    if (m) m->ptr = NULL;
    vkUnmapMemory(g_vk.dev, A(VkDeviceMemory, 1));
}
// The game rounds its ranges to the console's 64 bytes; a PC GPU may want more (nonCoherentAtomSize). Ranges are widened, and
// where that could pass the block's end, the rest of it is taken whole.
static void mapped_ranges(Cpu *c, VkResult (VKAPI_PTR *fn)(VkDevice, uint32_t, const VkMappedMemoryRange *)) {
    const VkMappedMemoryRange *r = A(const VkMappedMemoryRange *, 2);
    uint64_t atom = g_vk.props.limits.nonCoherentAtomSize;
    VkResult res = VK_SUCCESS;
    for (uint32_t i = 0; i < A(uint32_t, 1) && res == VK_SUCCESS; i++) {
        VkMappedMemoryRange m = r[i];
        uint64_t end = m.size == VK_WHOLE_SIZE ? VK_WHOLE_SIZE : m.offset + m.size;
        if (m.offset % atom || (end != VK_WHOLE_SIZE && end % atom)) m.offset -= m.offset % atom, m.size = VK_WHOLE_SIZE;
        res = fn(g_vk.dev, 1, &m);
    }
    c->x[0] = (uint32_t)res;
}
GUEST_VK("vkFlushMappedMemoryRanges", g_vkFlushMappedMemoryRanges) { mapped_ranges(c, vkFlushMappedMemoryRanges); }
GUEST_VK("vkInvalidateMappedMemoryRanges", g_vkInvalidateMappedMemoryRanges) { mapped_ranges(c, vkInvalidateMappedMemoryRanges); }
PASS(vkCreateBuffer, 2)
GUEST_VK("vkDestroyBuffer", g_vkDestroyBuffer) {
    if (A(VkBuffer, 1)) free(vk_guest_take((uint64_t)A(VkBuffer, 1)));
    vkDestroyBuffer(g_vk.dev, A(VkBuffer, 1), NULL);
}
PASS(vkGetBufferMemoryRequirements, -1)
GUEST_VK("vkBindBufferMemory", g_vkBindBufferMemory) {
    VkResult r = vkBindBufferMemory(g_vk.dev, A(VkBuffer, 1), A(VkDeviceMemory, 2), c->x[3]);
    GuestBuf *b = vk_guest_get((uint64_t)A(VkBuffer, 1));
    if (!b) vk_guest_put((uint64_t)A(VkBuffer, 1), b = calloc(1, sizeof *b));
    *b = (GuestBuf){A(VkDeviceMemory, 2), c->x[3]};
    c->x[0] = (uint32_t)r;
}

VkFormat vk_guest_format(VkFormat f) {
    if (f != VK_FORMAT_D24_UNORM_S8_UINT) return f;
    static VkFormat depth;
    if (!depth) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        depth = p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT ? f : VK_FORMAT_D32_SFLOAT_S8_UINT;
        if (depth != f) LOG("[vk] no 24-bit depth on this GPU: 32-bit float instead\n");
    }
    return depth;
}

GUEST_VK("vkCreateImage", g_vkCreateImage) {
    VkImageCreateInfo copy = *A(const VkImageCreateInfo *, 1), *ci = &copy;
    ci->format = vk_guest_format(ci->format);
    VkImageFormatProperties fp;
    VkResult ok = vkGetPhysicalDeviceImageFormatProperties(g_vk.phys, ci->format, ci->imageType, ci->tiling, ci->usage, ci->flags, &fp);
    {   // each kind of image once (which formats, tilings and uses the game relies on - it never asks what's offered)
        static struct { uint32_t format, tiling, usage, flags, layout; } seen[256];
        static int nseen;
        static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&lock);
        bool found = false;
        for (int i = 0; i < nseen && !found; i++)
            found = seen[i].format == ci->format && seen[i].tiling == ci->tiling && seen[i].usage == ci->usage && seen[i].flags == ci->flags &&
                    seen[i].layout == ci->initialLayout;
        if (!found && nseen < 256) {
            seen[nseen].format = ci->format, seen[nseen].tiling = ci->tiling, seen[nseen].usage = ci->usage;
            seen[nseen].flags = ci->flags, seen[nseen++].layout = ci->initialLayout;
            if (vk_trace_level() || ok != VK_SUCCESS)
                LOG("[gvk] image: format %d %s usage %#x flags %#x layout %d, first %ux%ux%u, %u levels, %u layers%s\n", ci->format,
                    ci->tiling == VK_IMAGE_TILING_LINEAR ? "linear" : ci->tiling == VK_IMAGE_TILING_OPTIMAL ? "optimal" : "other tiling",
                    ci->usage, ci->flags, ci->initialLayout, ci->extent.width, ci->extent.height, ci->extent.depth, ci->mipLevels,
                    ci->arrayLayers, ok == VK_SUCCESS ? "" : ": NOT OFFERED by this GPU");
            for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) LOG("[gvk]   structure %d\n", s->sType);
        }
        pthread_mutex_unlock(&lock);
    }
    VkResult r = vkCreateImage(g_vk.dev, ci, NULL, A(VkImage *, 3));
    if (r == VK_SUCCESS) {
        VkImage img = *A(VkImage *, 3);
        GuestImage *g = calloc(1, sizeof *g);
        if (!g) FATAL("out of memory\n");
        *g = (GuestImage){.img = img, .format = ci->format, .w = ci->extent.width, .h = ci->extent.height, .levels = ci->mipLevels,
                          .layers = ci->arrayLayers, .usage = ci->usage, .linear = ci->tiling == VK_IMAGE_TILING_LINEAR};
        vk_guest_put((uint64_t)img, g);
        if (ci->initialLayout == VK_IMAGE_LAYOUT_UNDEFINED) vk_guest_image_made(img, ci->format);
    }
    c->x[0] = (uint32_t)r;
}
GUEST_VK("vkDestroyImage", g_vkDestroyImage) {
    vk_guest_image_gone(A(VkImage, 1));
    GuestImage *g = A(VkImage, 1) ? vk_guest_take((uint64_t)A(VkImage, 1)) : NULL;
    const bool staging = g && g->linear && !(g->usage & VK_IMAGE_USAGE_SAMPLED_BIT);  // (copied from, never drawn with)
    if (g) vk_scale_image_gone(g), between_image_gone(g), vk_prompts_image_gone(g), vk_texpack_image_gone(g), free(g);
    if (staging) vkDestroyImage(g_vk.dev, A(VkImage, 1), NULL);
    else between_late(A(VkImage, 1), VK_NULL_HANDLE, VK_NULL_HANDLE);
}
PASS(vkGetImageMemoryRequirements, -1)
PASS(vkGetImageMemoryRequirements2, -1)
PASS(vkGetImageSubresourceLayout, -1)
GUEST_VK("vkBindImageMemory", g_vkBindImageMemory) {
    VkImage img = A(VkImage, 1);
    c->x[0] = (uint32_t)vkBindImageMemory(g_vk.dev, img, A(VkDeviceMemory, 2), c->x[3]);
    GuestImage *g = vk_guest_get((uint64_t)img);
    if (g) g->mem = A(VkDeviceMemory, 2), g->at = c->x[3];
    vk_guest_image_bound(img);
}
GUEST_VK("vkCreateImageView", g_vkCreateImageView) {
    VkImageViewCreateInfo ci = *A(const VkImageViewCreateInfo *, 1);
    ci.format = vk_guest_format(ci.format);
    VkResult r = vkCreateImageView(g_vk.dev, &ci, NULL, A(VkImageView *, 3));
    if (r == VK_SUCCESS) {
        GuestView *v = malloc(sizeof *v);
        if (!v) FATAL("out of memory\n");
        *v = (GuestView){.img = vk_guest_get((uint64_t)ci.image), .image = ci.image, .format = ci.format, .ci = ci};
        vk_guest_put((uint64_t)*A(VkImageView *, 3), v);
    }
    c->x[0] = (uint32_t)r;
}
GUEST_VK("vkDestroyImageView", g_vkDestroyImageView) {
    VkImageView v = A(VkImageView, 1);
    GuestView *g = v ? vk_guest_take((uint64_t)v) : NULL;
    if (g) vk_scale_view_gone(g), between_view_gone(g), free(g);
    between_late(VK_NULL_HANDLE, v, VK_NULL_HANDLE);
}
GUEST_VK("vkCreateSampler", g_vkCreateSampler) {
    VkResult r = vkCreateSampler(g_vk.dev, A(const VkSamplerCreateInfo *, 1), NULL, A(VkSampler *, 3));
    if (r == VK_SUCCESS) tape_sampler(*A(VkSampler *, 3), true);
    c->x[0] = (uint32_t)r;
}
GUEST_VK("vkDestroySampler", g_vkDestroySampler) {
    tape_sampler(A(VkSampler, 1), false);
    vkDestroySampler(g_vk.dev, A(VkSampler, 1), NULL);
}

// ================================================================== shaders, pipelines, descriptors
static _Atomic uint32_t n_modules, n_pipelines;
static _Atomic uint64_t pipeline_ns;

GUEST_VK("vkCreateShaderModule", g_vkCreateShaderModule) {
    const VkShaderModuleCreateInfo *ci = A(const VkShaderModuleCreateInfo *, 1);
    uint32_t id = n_modules++;
    if (ENV("LARECOMP_VK_DUMP_SPIRV")) {  // (test) every shader the game makes: build/spirv/<n>.spv
        char path[64];
        mkdir("build", 0755), mkdir("build/spirv", 0755);
        snprintf(path, sizeof path, "build/spirv/%05u.spv", id);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(ci->pCode, 1, ci->codeSize, f); fclose(f); }
    }
    size_t n = 0;
    uint32_t *fixed = vk_spirv_fix(ci->pCode, ci->codeSize / 4, &n);
    VkShaderModuleCreateInfo mi = *ci;
    if (fixed) mi.pCode = fixed, mi.codeSize = n * 4;
    c->x[0] = (uint32_t)vkCreateShaderModule(g_vk.dev, &mi, NULL, A(VkShaderModule *, 3));
    if (ENV("LARECOMP_VK_DUMP_SPIRV")) vk_guest_put((uint64_t)*A(VkShaderModule *, 3), (void *)(uintptr_t)(id + 1));
    free(fixed);
}
PASS(vkDestroyShaderModule, 2)

// The game's pipelines go through our pipeline cache (cache/vk_pipelines.bin), not the ones it makes: those start from
// the game's own files, made by the console's driver for the console's GPU
GUEST_VK("vkCreateGraphicsPipelines", g_vkCreateGraphicsPipelines) {
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, A(uint32_t, 2), A(const VkGraphicsPipelineCreateInfo *, 3), NULL,
                                           A(VkPipeline *, 5));
    uint64_t took = SDL_GetTicksNS() - t0;
    n_pipelines += A(uint32_t, 2);
    for (uint32_t i = 0; i < A(uint32_t, 2) && r == VK_SUCCESS; i++) {
        GuestPipe *p = vk_guest_get((uint64_t)A(VkPipeline *, 5)[i]);
        if (!p) vk_guest_put((uint64_t)A(VkPipeline *, 5)[i], p = malloc(sizeof *p));
        if (!p) FATAL("out of memory\n");
        VkPipelineLayout l = A(const VkGraphicsPipelineCreateInfo *, 3)[i].layout;
        *p = (GuestPipe){.layout = l, .sets = (uint32_t)(uintptr_t)vk_guest_get((uint64_t)l)};
        const VkGraphicsPipelineCreateInfo *pi = A(const VkGraphicsPipelineCreateInfo *, 3) + i;
        if (ENV("LARECOMP_VK_DUMP_SPIRV"))
            for (uint32_t k = 0; k < pi->stageCount; k++)
                LOG("[shader] pipeline %llx: %s %05d.spv\n", (unsigned long long)(uint64_t)A(VkPipeline *, 5)[i], pi->pStages[k].stage == VK_SHADER_STAGE_VERTEX_BIT ? "vertex" : "fragment",
                    (int)(uintptr_t)vk_guest_get((uint64_t)pi->pStages[k].module) - 1);
        const VkPipelineVertexInputStateCreateInfo *vi = pi->pVertexInputState;
        for (uint32_t k = 0; vi && k < vi->vertexAttributeDescriptionCount; k++) {
            const VkVertexInputAttributeDescription *d = &vi->pVertexAttributeDescriptions[k];
            if (d->location) continue;
            p->position.format = d->format, p->position.at = d->offset, p->position.binding = d->binding;
            for (uint32_t q = 0; q < vi->vertexBindingDescriptionCount; q++)
                if (vi->pVertexBindingDescriptions[q].binding == d->binding) p->position.stride = vi->pVertexBindingDescriptions[q].stride;
        }
    }
    pipeline_ns += took;
    atomic_store(&vk_last_build_ns, plat_now_ns());
    static _Atomic int nslow;
    if (took > 100000000ull && nslow++ < 60) LOG("[shader] slow pipeline build: %.0f ms (pipeline %u)\n", took / 1e6, n_pipelines);
    if (r != VK_SUCCESS) LOG("[gvk] vkCreateGraphicsPipelines: %d\n", r);
    c->x[0] = (uint32_t)r;
}
PASS(vkDestroyPipeline, 2)
GUEST_VK("vkCreatePipelineCache", g_vkCreatePipelineCache) {
    const VkPipelineCacheCreateInfo *ci = A(const VkPipelineCacheCreateInfo *, 1);
    LOG("[gvk] pipeline cache with %zu KB of the game's\n", ci->initialDataSize >> 10);
    VkPipelineCacheCreateInfo empty = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    c->x[0] = (uint32_t)vkCreatePipelineCache(g_vk.dev, &empty, NULL, A(VkPipelineCache *, 3));
}
PASS(vkDestroyPipelineCache, 2)
PASS(vkMergePipelineCaches, -1)
PASS(vkGetPipelineCacheData, -1)
GUEST_VK("vkCreatePipelineLayout", g_vkCreatePipelineLayout) {
    VkResult r = vkCreatePipelineLayout(g_vk.dev, A(const VkPipelineLayoutCreateInfo *, 1), NULL, A(VkPipelineLayout *, 3));
    if (r == VK_SUCCESS) vk_guest_put((uint64_t)*A(VkPipelineLayout *, 3), (void *)(uintptr_t)A(const VkPipelineLayoutCreateInfo *, 1)->setLayoutCount);
    c->x[0] = (uint32_t)r;
}
PASS(vkDestroyPipelineLayout, 2)
GUEST_VK("vkCreateDescriptorSetLayout", g_vkCreateDescriptorSetLayout) {
    VkResult r = vkCreateDescriptorSetLayout(g_vk.dev, A(const VkDescriptorSetLayoutCreateInfo *, 1), NULL, A(VkDescriptorSetLayout *, 3));
    if (r == VK_SUCCESS) tape_layout_made(*A(VkDescriptorSetLayout *, 3), A(const VkDescriptorSetLayoutCreateInfo *, 1));
    c->x[0] = (uint32_t)r;
}
PASS(vkDestroyDescriptorSetLayout, 2)
PASS(vkCreateDescriptorPool, 2)
PASS(vkDestroyDescriptorPool, 2)
GUEST_VK("vkAllocateDescriptorSets", g_vkAllocateDescriptorSets) {
    const VkDescriptorSetAllocateInfo *ai = A(const VkDescriptorSetAllocateInfo *, 1);
    VkResult r = vkAllocateDescriptorSets(g_vk.dev, ai, A(VkDescriptorSet *, 2));
    for (uint32_t i = 0; r == VK_SUCCESS && i < ai->descriptorSetCount; i++) tape_set_made(A(VkDescriptorSet *, 2)[i], ai->pSetLayouts[i]);
    c->x[0] = (uint32_t)r;
}
PASS(vkFreeDescriptorSets, -1)
GUEST_VK("vkCreateFramebuffer", g_vkCreateFramebuffer) {
    const VkFramebufferCreateInfo *ci = A(const VkFramebufferCreateInfo *, 1);
    VkResult r = vkCreateFramebuffer(g_vk.dev, ci, NULL, A(VkFramebuffer *, 3));
    if (r == VK_SUCCESS) {
        GuestFb *f = calloc(1, sizeof *f);
        if (!f) FATAL("out of memory\n");
        f->n = ci->attachmentCount, f->w = ci->width, f->h = ci->height, f->pass = ci->renderPass;
        for (uint32_t i = 0; i < f->n && i < 4; i++) f->view[i] = vk_guest_get((uint64_t)ci->pAttachments[i]);
        vk_guest_put((uint64_t)*A(VkFramebuffer *, 3), f);
    }
    c->x[0] = (uint32_t)r;
}
GUEST_VK("vkDestroyFramebuffer", g_vkDestroyFramebuffer) {
    VkFramebuffer f = A(VkFramebuffer, 1);
    GuestFb *g = f ? vk_guest_take((uint64_t)f) : NULL;
    if (g) vk_scale_framebuffer_gone(g), between_framebuffer_gone(g), free(g);
    between_late(VK_NULL_HANDLE, VK_NULL_HANDLE, f);
}
PASS(vkCreateQueryPool, 2)
PASS(vkDestroyQueryPool, 2)
PASS(vkGetQueryPoolResults, -1)

// ================================================================== commands (the rest: guest_cmd.c)
PASS(vkAllocateCommandBuffers, -1)
PASS(vkFreeCommandBuffers, -1)
PASS(vkResetCommandBuffer, -1)
PASS(vkEndCommandBuffer, -1)
PASS(vkCmdWriteTimestamp, -1)

// ================================================================== the console's window surface and swapchain
#define SURFACE ((VkSurfaceKHR)0x5355524641434501ull)  // (never given to the host's driver)
#define SWAPCHAIN ((VkSwapchainKHR)0x5357415043484e01ull)
#define GIMAGES 4
static struct {
    uint32_t n, next, width, height;
    VkFormat format;
    struct { VkImage img; VkDeviceMemory mem; VkImageView view; uint64_t shown; } im[GIMAGES];  // (shown: the last picture of it, show_seq)
    int last;  // the image presented last, -1 none
} gsc = {.last = -1};

GUEST_VK("vkCreateViSurfaceNN", g_vkCreateViSurfaceNN) {
    *A(VkSurfaceKHR *, 3) = SURFACE;
    c->x[0] = VK_SUCCESS;
}
GUEST_VK("vkDestroySurfaceKHR", g_vkDestroySurfaceKHR) { (void)c; }
GUEST_VK("vkGetPhysicalDeviceSurfaceSupportKHR", g_vkGetPhysicalDeviceSurfaceSupportKHR) {
    *A(VkBool32 *, 3) = VK_TRUE;
    c->x[0] = VK_SUCCESS;
}
GUEST_VK("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", g_vkGetPhysicalDeviceSurfaceCapabilitiesKHR) {
    *A(VkSurfaceCapabilitiesKHR *, 2) = (VkSurfaceCapabilitiesKHR){
        .minImageCount = 2, .maxImageCount = GIMAGES, .currentExtent = {1920, 1080}, .minImageExtent = {1, 1}, .maxImageExtent = {3840, 2160},
        .maxImageArrayLayers = 1,
        // (the console's driver: Inherit, which the game asks for and checks)
        .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR | VK_SURFACE_TRANSFORM_INHERIT_BIT_KHR,
        .currentTransform = VK_SURFACE_TRANSFORM_INHERIT_BIT_KHR,
        .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        .supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT};
    c->x[0] = VK_SUCCESS;
}
static VkResult give_list(uint32_t *n, void *out, const void *list, uint32_t count, size_t each) {
    if (!out) { *n = count; return VK_SUCCESS; }
    bool all = *n >= count;
    if (!all) count = *n;
    memcpy(out, list, count * each);
    *n = count;
    return all ? VK_SUCCESS : VK_INCOMPLETE;
}
GUEST_VK("vkGetPhysicalDeviceSurfaceFormatsKHR", g_vkGetPhysicalDeviceSurfaceFormatsKHR) {
    static const VkSurfaceFormatKHR f[] = {{VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
                                           {VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
                                           {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}};
    c->x[0] = (uint32_t)give_list(A(uint32_t *, 2), A(void *, 3), f, 3, sizeof f[0]);
}
GUEST_VK("vkGetPhysicalDeviceSurfacePresentModesKHR", g_vkGetPhysicalDeviceSurfacePresentModesKHR) {
    static const VkPresentModeKHR m[] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR};
    c->x[0] = (uint32_t)give_list(A(uint32_t *, 2), A(void *, 3), m, 2, sizeof m[0]);
}

// ---- drawing the game's image into the window
static VkDescriptorSetLayout set_layout;
static VkPipelineLayout pipe_layout;
static VkPipeline show_pipe;
static VkDescriptorPool set_pool;
#define SETS 32  // (a picture's is written again 32 pictures on)
static VkDescriptorSet shown_sets[SETS];

static void present_pipeline(void) {
    static VkRenderPass made_for;
    if (show_pipe && made_for == g_vk.pass) return;
    made_for = g_vk.pass;
    if (!set_layout) {
        VkSampler s = vk_linear_sampler();
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &s};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &set_layout));
        VkPipelineLayoutCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_layout,
                                         .pushConstantRangeCount = 1, .pPushConstantRanges = &(VkPushConstantRange){VK_SHADER_STAGE_FRAGMENT_BIT, 0, 12}};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &pi, NULL, &pipe_layout));
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, SETS};
        VkDescriptorPoolCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                         .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, .maxSets = SETS,
                                         .poolSizeCount = 1, .pPoolSizes = &ps};
        VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &di, NULL, &set_pool));
    }
    static const char vs[] =
        "#version 450\nlayout(location = 0) out vec2 uv;\n"
        "void main() { uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2); gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0); }\n";
    static const char fs[] =
        "#version 450\nlayout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 color;\n"
        "layout(binding = 0) uniform sampler2D img;\nlayout(push_constant) uniform P { float over, from, gamma; };\n"
        "void main() {\n    color = vec4(texture(img, uv).rgb, 1.0);\n"
        "    if (gamma != 1.0) color.rgb = pow(clamp(color.rgb, 0.0, 1.0), vec3(1.0 / gamma));\n"
        "    if (over > 0.0) {\n"  // (HDR: hdr.c)
        "        float k = smoothstep(from, 1.0, max(color.r, max(color.g, color.b)));\n"
        "        color.rgb *= pow(1.0 + over * k * k, 1.0 / 2.2);\n    }\n}\n";
    VkShaderModule vm = vk_glsl(vs, false, "present.vert"), fm = vk_glsl(fs, true, "present.frag");
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vm, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fm, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dy[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dy};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st,
                                       .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pColorBlendState = &cbs, .pDynamicState = &ds, .layout = pipe_layout,
                                       .renderPass = g_vk.pass};
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &show_pipe));
    vkDestroyShaderModule(g_vk.dev, vm, NULL);
    vkDestroyShaderModule(g_vk.dev, fm, NULL);
}

static VkFormat unorm_of(VkFormat f) {  // the bytes the game wrote are what the window shows
    return f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : f;
}

static void show_wait(uint64_t seq);
static uint64_t show_seq;
static void swapchain_free(void) {
    show_wait(show_seq);
    if (!gsc.n) return;
    vk_idle();
    for (uint32_t i = 0; i < gsc.n; i++) {
        GuestImage *gi = vk_guest_take((uint64_t)gsc.im[i].img);
        if (gi) vk_scale_image_gone(gi), between_image_gone(gi), free(gi);
        vkDestroyImageView(g_vk.dev, gsc.im[i].view, NULL);
        vkDestroyImage(g_vk.dev, gsc.im[i].img, NULL);
        vkFreeMemory(g_vk.dev, gsc.im[i].mem, NULL);
    }
    memset(&gsc, 0, sizeof gsc);
    gsc.last = -1;
}

GUEST_VK("vkCreateSwapchainKHR", g_vkCreateSwapchainKHR) {
    const VkSwapchainCreateInfoKHR *ci = A(const VkSwapchainCreateInfoKHR *, 1);
    LOG("[gvk] the game's swapchain: %ux%u, format %d, %u images, usage %#x, present mode %d\n", ci->imageExtent.width, ci->imageExtent.height,
        ci->imageFormat, ci->minImageCount, ci->imageUsage, ci->presentMode);
    swapchain_free();
    present_pipeline();
    gsc.n = ci->minImageCount < 2 ? 2 : ci->minImageCount > GIMAGES ? GIMAGES : ci->minImageCount;
    gsc.width = ci->imageExtent.width, gsc.height = ci->imageExtent.height, gsc.format = ci->imageFormat;
    VkFormat show = unorm_of(gsc.format);
    for (uint32_t i = 0; i < gsc.n; i++) {
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = show != gsc.format ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                                .imageType = VK_IMAGE_TYPE_2D, .format = gsc.format, .extent = {gsc.width, gsc.height, 1}, .mipLevels = 1,
                                .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = ci->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VK_CHECK(vkCreateImage(g_vk.dev, &ii, NULL, &gsc.im[i].img));
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g_vk.dev, gsc.im[i].img, &mr);
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                   .memoryTypeIndex = vk_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
        VK_CHECK(vkAllocateMemory(g_vk.dev, &ai, NULL, &gsc.im[i].mem));
        vk_guest_image_made(gsc.im[i].img, gsc.format);
        GuestImage *gi = calloc(1, sizeof *gi);
        if (!gi) FATAL("out of memory\n");
        *gi = (GuestImage){.img = gsc.im[i].img, .format = gsc.format, .w = gsc.width, .h = gsc.height, .levels = 1, .layers = 1, .usage = ii.usage};
        vk_guest_put((uint64_t)gsc.im[i].img, gi);
        VK_CHECK(vkBindImageMemory(g_vk.dev, gsc.im[i].img, gsc.im[i].mem, 0));
        vk_guest_image_bound(gsc.im[i].img);
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = gsc.im[i].img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                    .format = show, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &gsc.im[i].view));
    }
    *A(VkSwapchainKHR *, 3) = SWAPCHAIN;
    c->x[0] = VK_SUCCESS;
}
GUEST_VK("vkDestroySwapchainKHR", g_vkDestroySwapchainKHR) {
    if (A(VkSwapchainKHR, 1) == SWAPCHAIN) swapchain_free();
}
GUEST_VK("vkGetSwapchainImagesKHR", g_vkGetSwapchainImagesKHR) {
    VkImage im[GIMAGES];
    for (uint32_t i = 0; i < gsc.n; i++) im[i] = gsc.im[i].img;
    c->x[0] = (uint32_t)give_list(A(uint32_t *, 2), A(void *, 3), im, gsc.n, sizeof im[0]);
}
GUEST_VK("vkAcquireNextImageKHR", g_vkAcquireNextImageKHR) {
    VkSemaphore sem = A(VkSemaphore, 3);
    VkFence fence = A(VkFence, 4);
    *A(uint32_t *, 5) = gsc.next;
    show_wait(gsc.im[gsc.next].shown);  // (a picture of it that waits for its time)
    gsc.next = (gsc.next + 1) % gsc.n;
    if (sem || fence) {  // (signaled after everything before it on the queue: the window's copy of that image too)
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .signalSemaphoreCount = sem ? 1 : 0, .pSignalSemaphores = &sem};
        vk_queue_lock();
        vkQueueSubmit(g_vk.queue, 1, &si, fence);
        vk_queue_unlock();
    }
    c->x[0] = VK_SUCCESS;
}

// ---- presenting
static uint64_t total_frames;
uint64_t renderer_present_count(void) { return total_frames; }
uint64_t vk_frame_counter(void) { return total_frames; }
static _Atomic uint32_t g_game_rect_bits[4];  // where the game's image is in the window, 0..1: x, y, width, height
void vk_game_rect(float r[4]) {
    for (int i = 0; i < 4; i++) {
        uint32_t b = g_game_rect_bits[i];
        memcpy(&r[i], &b, 4);
    }
    if (r[2] <= 0 || r[3] <= 0) r[0] = r[1] = 0, r[2] = r[3] = 1;  // (nothing presented yet)
}

// LARECOMP_SHOT_AT=<frame>,...: the window at those frames -> build/frames/frame_N.png (or LARECOMP_SHOT_DIR);
// LARECOMP_WINDOW_SHOT=<frame> -> build/window.png, LARECOMP_EXIT_AFTER_SHOT: the program ends there
static const char *shot_for(uint64_t frame, bool *last) {
    static char path[512];
    extern char g_window_shot_request[256];  // ("shot" in LARECOMP_HOST_INPUT, runtime/hle/input.c)
    if (g_window_shot_request[0]) {
        snprintf(path, sizeof path, "%s", g_window_shot_request);
        g_window_shot_request[0] = 0;
        return path;
    }
    const char *one = ENV("LARECOMP_WINDOW_SHOT"), *list = ENV("LARECOMP_SHOT_AT"), *dir = ENV("LARECOMP_SHOT_DIR");
    if (one && strtoull(one, NULL, 10) == frame) {
        *last = ENV("LARECOMP_EXIT_AFTER_SHOT") != NULL;
        return ENV("LARECOMP_SHOT_PATH") ? ENV("LARECOMP_SHOT_PATH") : "build/window.png";
    }
    for (const char *p = list; p && *p;) {
        char *e;
        uint64_t at = strtoull(p, &e, 10);
        if (at == frame) {
            if (!dir) dir = "build/frames";
            mkdir("build", 0755), mkdir(dir, 0755);
            snprintf(path, sizeof path, "%s/frame_%05llu.png", dir, (unsigned long long)frame);
            return path;
        }
        p = *e == ',' ? e + 1 : NULL;
    }
    return NULL;
}

// ---- pictures in the window
// The game's own frames, and with more than 60 a second the ones in between (between.c). A thread of its own shows those
// at their times, while the game goes on with its next frame; without them the game's thread shows its frames itself.
typedef struct {
    VkImageView view;
    float shape;       // picture_shape() as the game drew it
    uint64_t crop;     // g_layer_crop
    uint64_t due;      // plat_now_ns time
    uint64_t frame;    // the game's
    int part;          // 0: the last one of it; else which, from 1
} Show;
static float window_w, window_h;  // the game's picture in the window, pixels
static _Atomic uint64_t shown_count, shown_gap;
static _Atomic uint32_t shown_rate_x10;
double vk_shown_rate(void) { return shown_rate_x10 / 10.0; }
static double shown_sq, shown_sum;  // (milliseconds between pictures: for their spread)
static uint32_t shown_n;
static float game_aspect(float shape) { return (float)gsc.width / (float)gsc.height * shape; }

static void draw_show(const Show *p) {
    static const float black[4] = {0, 0, 0, 1};
    if (!vk_frame_acquire()) return;
    VkCommandBuffer cb = vk_frame_cmd();
    vk_full_barrier(cb);  // (drawn before it's read)
    static int at;
    VkDescriptorSet *set = &shown_sets[at = (at + 1) % SETS];
    if (!*set) {
        VkDescriptorSetAllocateInfo si = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = set_pool,
                                          .descriptorSetCount = 1, .pSetLayouts = &set_layout};
        VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &si, set));
    }
    VkDescriptorImageInfo di = {.imageView = p->view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = *set, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &di};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vk_frame_pass(black);
    present_pipeline();
    float dw = (float)g_vk.sc_extent.width, dh = (float)g_vk.sc_extent.height;
    float ga = game_aspect(p->shape), vw = dw, vh = dh;
    if (dw / dh > ga) vw = dh * ga;
    else vh = dw / ga;
    VkViewport vp = {(dw - vw) / 2, (dh - vh) / 2, vw, vh, 0, 1};
    const float rect[4] = {vp.x / dw, vp.y / dh, vw / dw, vh / dh};
    for (int i = 0; i < 4; i++) {
        uint32_t b;
        memcpy(&b, &rect[i], 4);
        g_game_rect_bits[i] = b;
    }
    {   // (the part of it the game shows: the rest falls outside)
        uint64_t k = p->crop;
        float cx = (float)(k & 0xFFFF), cy = (float)(k >> 16 & 0xFFFF), cw = (float)(k >> 32 & 0xFFFF), ch = (float)(k >> 48);
        float gw = (float)gsc.width, gh = (float)gsc.height;
        VkRect2D part = {{(int32_t)lroundf(vp.x), (int32_t)lroundf(vp.y)}, {(uint32_t)lroundf(vw), (uint32_t)lroundf(vh)}};
        vkCmdSetScissor(cb, 0, 1, &part);
        if (cw > 0 && ch > 0 && cx + cw <= gw && cy + ch <= gh)
            vp = (VkViewport){vp.x - cx * vw / cw, vp.y - cy * vh / ch, vw * gw / cw, vh * gh / ch, 0, 1};
    }
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, show_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, set, 0, NULL);
    float light[3];  // (HDR's two, then the Video page's gamma: the middle tones, black and white kept)
    vk_hdr_show(light);
    light[2] = g_settings.gamma >= 0.5f && g_settings.gamma <= 1.5f ? g_settings.gamma : 1.0f;
    vkCmdPushConstants(cb, pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof light, light);
    if (!skip_running()) vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdSetScissor(cb, 0, 1, &(VkRect2D){{0, 0}, g_vk.sc_extent});
    {   // (test) LARECOMP_MENU_AT=<frame>: the menu opens there
        const char *e = ENV("LARECOMP_MENU_AT");
        if (e && !p->part && strtoull(e, NULL, 10) == p->frame) { extern void menu_test_open(void); menu_test_open(); }
    }
    menu_render((void *)cb, g_vk.sc_extent.width, g_vk.sc_extent.height);
    bool last = false;
    const char *shot = p->part && !ENV("LARECOMP_SHOT_BETWEEN") ? NULL : shot_for(p->frame, &last);
    char path[540];
    if (shot && p->part) {  // (test) LARECOMP_SHOT_BETWEEN=1: the pictures in between too, frame_N_<part>.png
        snprintf(path, sizeof path, "%.*s_%d.png", (int)strlen(shot) - 4, shot, p->part);
        shot = path, last = false;
    }
    vk_frame_end(shot);
    shown_count++;
    {   // how evenly: the longest between two
        static uint64_t last_ns;
        uint64_t now = plat_now_ns(), gap = last_ns ? now - last_ns : 0;
        last_ns = now;
        if (gap > shown_gap) shown_gap = gap;
        static uint64_t since, n0;
        if (now - since > 500000000ull) {
            if (since) shown_rate_x10 = (uint32_t)((double)(shown_count - n0) * 1e10 / (double)(now - since) + 0.5);
            since = now, n0 = shown_count;
        }
        if (gap) shown_sq += (double)gap * (double)gap * 1e-12, shown_sum += (double)gap * 1e-6, shown_n++;
    }
    if (last) { log_finish("a test's shot was taken"); fflush(stderr); _exit(0); }
}

#define SHOWS 64
static Show shows[SHOWS];
static uint64_t shows_done;  // (show_seq: the last one put there)
static bool show_thread;
static pthread_mutex_t show_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t show_cond = PTHREAD_COND_INITIALIZER;
static void *show_main(void *arg) {
    (void)arg;
    plat_thread_perf_core(PLAT_PERF_VSYNC);
    plat_thread_realtime(16666667);
    pthread_mutex_lock(&show_lock);
    for (;;) {
        while (shows_done == show_seq) pthread_cond_wait(&show_cond, &show_lock);
        Show p = shows[(shows_done + 1) % SHOWS];
        bool behind = show_seq > shows_done + 1 && shows[(shows_done + 2) % SHOWS].due <= plat_now_ns();  // (the next is due too)
        pthread_mutex_unlock(&show_lock);
        if (!behind || !p.part || ENV("LARECOMP_SHOT_BETWEEN")) {
            plat_sleep_until_ns(p.due);
            draw_show(&p);
        }
        pthread_mutex_lock(&show_lock);
        shows_done++;
        pthread_cond_broadcast(&show_cond);
    }
    return NULL;
}
static void show_wait(uint64_t seq) {  // until that one has been shown
    pthread_mutex_lock(&show_lock);
    while (shows_done < seq) pthread_cond_wait(&show_cond, &show_lock);
    pthread_mutex_unlock(&show_lock);
}
static uint64_t show_put(const Show *p) {
    pthread_mutex_lock(&show_lock);
    if (!show_thread) {
        pthread_t t;
        show_thread = true;
        pthread_create(&t, NULL, show_main, NULL);
        pthread_detach(t);
    }
    while (show_seq - shows_done >= SHOWS - 2) pthread_cond_wait(&show_cond, &show_lock);
    shows[(show_seq + 1) % SHOWS] = *p;
    uint64_t seq = ++show_seq;
    pthread_cond_broadcast(&show_cond);
    pthread_mutex_unlock(&show_lock);
    return seq;
}

static Show game_picture(int idx, uint64_t frame) {
    extern _Atomic uint64_t g_layer_crop;  // hle/vi.c
    return (Show){.view = vk_scale_presented(gsc.im[idx].img, gsc.im[idx].view, unorm_of(gsc.format)), .shape = picture_shape(),
                  .crop = g_layer_crop, .frame = frame};
}
void vk_guest_represent(void) {
    if (gsc.last < 0) { SDL_Delay(16); return; }
    show_wait(show_seq);
    static uint64_t again;  // (test shots: these are numbered from 10000000)
    Show p = game_picture(gsc.last, 10000000 + again++);
    draw_show(&p);
}

// The console's display holds the game to 60 frames a second (its swapchain is FIFO): when this one is due
static uint64_t pace_time(void) {
    static uint64_t next;
    const int speed = ENV("LARECOMP_UNCAPPED") ? 0 : game_speed();
    const uint64_t period = 16666667 / (uint64_t)(speed ? speed : 1);
    uint64_t now = plat_now_ns();
    if (!speed) return next = now;  // (test: how fast it can go)
    if (now > next + period) next = now;  // (late: no catching up in a burst)
    uint64_t t = next;
    next += period;
    return t;
}

// The frame, and the ones on the way to it, to the thread that shows them
static void present_between(int idx, uint64_t due) {
    static uint64_t n, last;  // frames of the game's since it began
    static int rate;
    const int r = between_rate();
    if (total_frames != last + 1) rate = 0;  // (it stopped for a while: fast-forward, a skipped scene)
    last = total_frames;
    if (r != rate) rate = r, n = 0, between_forget(), LOG("[between] %d pictures a second\n", r);
    const Tape *t = tape_present();
    n++;
    float part[8];
    int np = 0, out[8], g = 60, b = r;
    while (b) { int q = g % b; g = b, b = q; }
    for (uint64_t k = (n - 1) * (uint64_t)r / 60 + 1; k <= n * (uint64_t)r / 60 && np < 8; k++)
        part[np++] = (float)((double)(k * 60 - (n - 1) * (uint64_t)r) / r);
    between_frame(t, unorm_of(gsc.format), part, np, out);
    tape_done();
    Show own = game_picture(idx, total_frames + 1);
    for (int i = 0; i < np; i++) {
        Show p = own;
        p.due = due + (uint64_t)((part[i] - (float)g / (float)r) * 16666667.0f);
        p.part = i == np - 1 ? 0 : i + 1;
        bool game = out[i] < 0;
        if (!game) p.view = between_picture(out[i]);
        if (game && part[i] < 0.999f) p.part = 0;
        uint64_t seq = show_put(&p);
        if (game) {
            gsc.im[idx].shown = seq;
            if (part[i] < 0.999f) break;  // (nothing in between: it's shown for all of its time)
        }
    }
}

GUEST_VK("vkQueuePresentKHR", g_vkQueuePresentKHR) {
    const VkPresentInfoKHR *pi = A(const VkPresentInfoKHR *, 1);
    int idx = pi->swapchainCount ? (int)pi->pImageIndices[0] : 0;
    if (idx < 0 || (uint32_t)idx >= gsc.n) FATAL("present of image %d of %u\n", idx, gsc.n);
    gsc.last = idx;
    if (pi->waitSemaphoreCount) {  // (what's submitted next starts after the frame anyway, by its barrier)
        VkPipelineStageFlags st[8];
        for (uint32_t i = 0; i < pi->waitSemaphoreCount && i < 8; i++) st[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = pi->waitSemaphoreCount < 8 ? pi->waitSemaphoreCount : 8,
                           .pWaitSemaphores = pi->pWaitSemaphores, .pWaitDstStageMask = st};
        vk_queue_lock();
        vkQueueSubmit(g_vk.queue, 1, &si, VK_NULL_HANDLE);
        vk_queue_unlock();
    }
    between_sweep();
    vk_prompts_frame();
    uint64_t due = pace_time(), tp = plat_now_ns();
    if (between_on() && !ENV("LARECOMP_UNCAPPED")) {
        present_between(idx, due);
        plat_sleep_until_ns(due);
        if (g_timeline) timeline_note("pace", 0, tp);
    } else {
        if (tape_on()) tape_present(), tape_done();
        plat_sleep_until_ns(due);
        if (g_timeline) timeline_note("pace", 0, tp);
        show_wait(show_seq);
        static uint64_t last;  // (faster than 60 a second: those that can be seen, so V-Sync doesn't hold the game)
        if (game_speed() == 1 || plat_now_ns() - last > 14000000 || ENV("LARECOMP_SHOT_AT")) {
            last = plat_now_ns();
            Show p = game_picture(idx, total_frames + 1);
            draw_show(&p);
        }
    }
    {   // for the frames after it
        float dw = (float)g_vk.sc_extent.width, dh = (float)g_vk.sc_extent.height;
        picture_window(g_vk.sc_extent.width, g_vk.sc_extent.height);
        float ga = game_aspect(picture_shape());
        if (dw > 0 && dh > 0) window_w = dw / dh > ga ? dh * ga : dw, window_h = dw / dh > ga ? dh : dw / ga;
        vk_scale_set(window_w, window_h);
        vk_scale_frame();
    }
    if (pi->pResults) pi->pResults[0] = VK_SUCCESS;
    total_frames++;
    extern bool menu_is_open(void);  // runtime/ui/menu.mm: the game stands still behind it
    for (bool stood = false; menu_is_open(); stood = true) {
        if (!stood) between_forget();
        uint64_t t = plat_now_ns();
        vk_guest_represent();
        plat_sleep_until_ns(t + 1000000000ull / (uint64_t)between_rate());
    }
    extern void input_frame(uint64_t frame);
    input_frame(total_frames);
    extern void game_note_place(void);  // runtime/hle/game.c ([state])
    game_note_place();
    extern void fnprof_frame(uint64_t frame);
    fnprof_frame(total_frames);
    plat_sample_frame(total_frames);
    timeline_frame(total_frames);
    extern void log_frame_presented(void);  // runtime/log.c ([perf] every 30 s)
    log_frame_presented();
    static uint64_t frames, last_ns, shown0;
    static double max_gap, prev;
    uint64_t now = SDL_GetTicksNS();
    double t = now / 1e9;
    if (prev > 0 && t - prev > max_gap) max_gap = t - prev;
    prev = t;
    frames++;
    if (now - last_ns >= 2000000000ull) {
        static uint64_t passes0, splits0;
        uint64_t passes, splits, shown = shown_count;
        vk_guest_cmd_stats(&passes, &splits);
        if (last_ns)
            LOG("[vk] t=%.1f frame %llu %.1f fps (%.1f shown, %.1f +- %.2f ms, at most %.1f) max %.0f ms, %u shaders, %u pipelines (%.1f s), %llu MB in %u blocks, %.1f passes a frame (%.1f split)\n", t,
                (unsigned long long)total_frames, frames * 1e9 / (double)(now - last_ns), (double)(shown - shown0) * 1e9 / (double)(now - last_ns),
                shown_n ? shown_sum / shown_n : 0, shown_n ? sqrt(fmax(0, shown_sq / shown_n - shown_sum / shown_n * shown_sum / shown_n)) : 0, (double)shown_gap / 1e6,
                max_gap * 1000.0, n_modules, n_pipelines, pipeline_ns / 1e9, (unsigned long long)(mem_bytes >> 20), mem_count,
                (double)(passes - passes0) / (double)frames, (double)(splits - splits0) / (double)frames);
        passes0 = passes, splits0 = splits, shown0 = shown;
        shown_gap = 0, shown_sq = shown_sum = 0, shown_n = 0;
        max_gap = 0, frames = 0, last_ns = now;
    }
    c->x[0] = VK_SUCCESS;
}

// ---- for the rest of the runtime
void vk_crash_note(void) {
    LOG("[crash] %llu frames presented, %u shaders, %u pipelines, %llu MB of GPU memory in %u blocks\n", (unsigned long long)total_frames,
        n_modules, n_pipelines, (unsigned long long)(mem_bytes >> 20), mem_count);
}
