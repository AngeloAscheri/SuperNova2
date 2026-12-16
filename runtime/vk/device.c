// The Vulkan device, the window and its swapchain, and the frames drawn into it (the start screen's, the game's with
// the menus on top). What the game does with Vulkan is guest.c's.
#include "vk.h"
#include "../project.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <shaderc/shaderc.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../paths.h"
#include "../settings.h"
#include "../ui/menu.h"
#include "renderer.h"
extern bool vk_spirv_nonuniform;  // spirv.c

VkG g_vk = {.qlock = PTHREAD_MUTEX_INITIALIZER};
static SDL_Window *window;
static atomic_bool ui_ready;
static VkDebugUtilsMessengerEXT messenger;
_Atomic uint64_t vk_last_build_ns;
void log_finish(const char *how);  // runtime/log.c

void vk_queue_lock(void) { pthread_mutex_lock(&g_vk.qlock); }
void vk_queue_unlock(void) { pthread_mutex_unlock(&g_vk.qlock); }
void vk_idle(void) {
    vk_queue_lock();
    vkDeviceWaitIdle(g_vk.dev);
    vk_queue_unlock();
}

// ================================================================== instance / device
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type, (void)user;
    static _Atomic int n;
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && n++ < 300) LOG("[vk] %s\n", d->pMessage);
    return VK_FALSE;
}

static bool has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

// LARECOMP_VK_VALIDATION=1: Khronos validation layer (MSYS2 package vulkan-validation-layers)
static void create_instance(void) {
    Uint32 n_sdl = 0;
    const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n_sdl);
    const char *ext[24];
    uint32_t n_ext = 0;
    for (Uint32 i = 0; i < n_sdl && n_ext < 16; i++) ext[n_ext++] = sdl_ext[i];
    VkInstanceCreateFlags flags = 0;
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
    VkExtensionProperties *ie = calloc(n ? n : 1, sizeof *ie);
    vkEnumerateInstanceExtensionProperties(NULL, &n, ie);
#ifdef __APPLE__  // MoltenVK is a portability driver: the loader lists it only to instances that ask for those
    if (has_ext(ie, n, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        bool listed = false;  // (SDL may already ask for it)
        for (uint32_t i = 0; i < n_ext; i++) listed |= !strcmp(ext[i], VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        if (!listed) ext[n_ext++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
        flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#endif
    bool validate = getenv("LARECOMP_VK_VALIDATION") != NULL;
    if (validate && !has_ext(ie, n, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) validate = false;
    if (validate) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(ie[i].extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) ext[n_ext++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME, g_vk.colorspaces = true;
    free(ie);
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    uint32_t loader = VK_API_VERSION_1_0;
    vkEnumerateInstanceVersion(&loader);
    if (loader < VK_API_VERSION_1_1) FATAL("the Vulkan loader is version 1.0: " PROJECT_NAME " needs Vulkan 1.1 or newer (update the GPU driver)\n");
    g_vk.api = loader < VK_API_VERSION_1_3 ? VK_MAKE_API_VERSION(0, 1, VK_API_VERSION_MINOR(loader), 0) : VK_API_VERSION_1_3;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = PROJECT_NAME,
                             .pEngineName = PROJECT_NAME, .apiVersion = g_vk.api};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .flags = flags, .pApplicationInfo = &app,
                               .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext,
                               .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers};
    VkResult r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    if (r != VK_SUCCESS && validate) {
        LOG("[vk] validation layer unavailable (%d); continuing without\n", r);
        ci.enabledLayerCount = 0;
        ci.enabledExtensionCount--;
        validate = false;
        r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    }
    if (r != VK_SUCCESS) FATAL("vkCreateInstance: %d (is a Vulkan driver installed?)\n", r);
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT f =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT,
            .pfnUserCallback = debug_cb};
        if (f) f(g_vk.inst, &mi, NULL, &messenger);
        LOG("[vk] validation on\n");
    }
}

// Discrete GPU first (LARECOMP_GPU=<index> picks one), then the newest Vulkan; needs a queue that can present
static void pick_device(void) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_vk.inst, &n, NULL);
    if (!n) FATAL("no Vulkan device\n");
    VkPhysicalDevice *pd = calloc(n, sizeof *pd);
    vkEnumeratePhysicalDevices(g_vk.inst, &n, pd);
    int want = getenv("LARECOMP_GPU") ? atoi(getenv("LARECOMP_GPU")) : -1, best = -1, best_score = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        LOG("[vk] gpu %u: %s (api %u.%u.%u)\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
            VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (p.apiVersion < VK_API_VERSION_1_1) continue;
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 30 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 20 : 10;
        score += (int)VK_API_VERSION_MINOR(p.apiVersion > VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : p.apiVersion);
        if ((int)i == want) score = 1000;
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) FATAL("no Vulkan 1.1 device (update the GPU driver)\n");
    g_vk.phys = pd[best];
    free(pd);
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &g_vk.mem);
    if (g_vk.props.apiVersion < g_vk.api) g_vk.api = VK_MAKE_API_VERSION(0, 1, VK_API_VERSION_MINOR(g_vk.props.apiVersion), 0);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq && g_vk.qfam == UINT32_MAX; i++) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &present);
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) g_vk.qfam = i;
    }
    free(qp);
    if (g_vk.qfam == UINT32_MAX) FATAL("no graphics+present queue\n");
    LOG("[vk] using %s\n", g_vk.props.deviceName);
    {
        extern void log_gpu_pci(unsigned vendor, unsigned device);  // (runtime/log.c)
        extern const char *log_gpu_memory(void);
        log_gpu_pci(g_vk.props.vendorID, g_vk.props.deviceID);
        if (log_gpu_memory()[0]) LOG("[vk] GPU memory: %s\n", log_gpu_memory());
    }
    {   // each vendor packs its driver version its own way: NVIDIA 10.8.8.6 bits, Intel's Windows driver its build,
        // the rest (Mesa, AMD) Vulkan's major.minor.patch
        uint32_t v = g_vk.props.driverVersion, vendor = g_vk.props.vendorID;
        char ver[48];
        if (vendor == 0x10de) snprintf(ver, sizeof ver, "%u.%02u", v >> 22, (v >> 14) & 0xff);
#ifdef _WIN32
        else if (vendor == 0x8086) snprintf(ver, sizeof ver, "%u.%u", v >> 14, v & 0x3fff);
#endif
        else snprintf(ver, sizeof ver, "%u.%u.%u", VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v));
        LOG("[vk] driver version %s (vendor %04x, device %04x)\n", ver, vendor, g_vk.props.deviceID);
    }
}

const char *vk_gpu_name(void) { return g_vk.props.deviceName; }
const char *vk_api_status(void) {
    static char s[32];
    snprintf(s, sizeof s, "Vulkan %u.%u", VK_API_VERSION_MAJOR(g_vk.api), VK_API_VERSION_MINOR(g_vk.api));
    return s;
}

static bool g_fault_ext;
// After VK_ERROR_DEVICE_LOST: what the driver says faulted (VK_EXT_device_fault), into the log
void vk_device_fault_report(void) {
    static int once;
    if (once++ || !g_fault_ext) return;
    PFN_vkGetDeviceFaultInfoEXT get = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetDeviceFaultInfoEXT");
    if (!get) return;
    VkDeviceFaultCountsEXT c = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (get(g_vk.dev, &c, NULL) != VK_SUCCESS) { LOG("[vk] device fault: no info\n"); return; }
    VkDeviceFaultAddressInfoEXT addr[16];
    VkDeviceFaultVendorInfoEXT vend[16];
    if (c.addressInfoCount > 16) c.addressInfoCount = 16;
    if (c.vendorInfoCount > 16) c.vendorInfoCount = 16;
    c.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = vend};
    get(g_vk.dev, &c, &info);
    LOG("[vk] device fault: %s\n", info.description);
    for (uint32_t i = 0; i < c.addressInfoCount; i++)
        LOG("[vk]   address type %d %#llx (precision %#llx)\n", addr[i].addressType,
            (unsigned long long)addr[i].reportedAddress, (unsigned long long)addr[i].addressPrecision);
    for (uint32_t i = 0; i < c.vendorInfoCount; i++)
        LOG("[vk]   vendor: %s (code %#llx data %#llx)\n", vend[i].description, (unsigned long long)vend[i].vendorFaultCode,
            (unsigned long long)vend[i].vendorFaultData);
}

// The device gets everything the GPU offers of Vulkan 1.0's features: it's made before the game asks for its own
// (guest.c vkCreateDevice hands it this one and logs what it wanted).
static void create_device(void) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
    const char *ext[16];
    uint32_t n_ext = 0;
    ext[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    bool fault = has_ext(ep, ne, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    if (fault) ext[n_ext++] = VK_EXT_DEVICE_FAULT_EXTENSION_NAME;
#ifdef VK_KHR_portability_subset
    if (has_ext(ep, ne, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME)) ext[n_ext++] = VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME;
#endif
    bool indexing = g_vk.api < VK_API_VERSION_1_2 && has_ext(ep, ne, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
    if (indexing) ext[n_ext++] = VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME;
    if (has_ext(ep, ne, VK_EXT_HDR_METADATA_EXTENSION_NAME)) ext[n_ext++] = VK_EXT_HDR_METADATA_EXTENSION_NAME;
    free(ep);
    g_fault_ext = fault;
    VkPhysicalDeviceFaultFeaturesEXT ff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT, .deviceFault = VK_TRUE};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = fault ? &ff : NULL};
    // the matrix buffers picked per vertex (spirv.c say_nonuniform): core in Vulkan 1.2, an extension before
    VkPhysicalDeviceDescriptorIndexingFeatures di_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES}, di_want = di_have;
    if (g_vk.api >= VK_API_VERSION_1_2 || indexing) {
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &di_have};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
        vk_spirv_nonuniform = di_want.shaderUniformBufferArrayNonUniformIndexing = di_have.shaderUniformBufferArrayNonUniformIndexing;
    }
    if (vk_spirv_nonuniform) di_want.pNext = f.pNext, f.pNext = &di_want;
    else LOG("[vk] warning: uniform buffers can't be picked per vertex on this GPU: characters may be torn apart\n");
    vkGetPhysicalDeviceFeatures(g_vk.phys, &f.features);
    f.features.robustBufferAccess = VK_FALSE;
    g_vk.features = f.features;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_vk.qfam,
                                  .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qi, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    VK_CHECK(vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev));
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));
}

// ---- the driver's pipeline cache: cache/vk_pipelines.bin, ours and the game's pipelines (guest.c merges the game's)
static size_t pc_saved_size;
static void pipeline_cache_load(void) {
    size_t sz = 0;
    void *data = NULL;
    FILE *fp = fopen("cache/vk_pipelines.bin", "rb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        sz = (size_t)ftell(fp);
        fseek(fp, 0, SEEK_SET);
        data = malloc(sz ? sz : 1);
        if (fread(data, 1, sz, fp) != sz) sz = 0;
        fclose(fp);
    }
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = sz, .pInitialData = data};
    if (vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache) != VK_SUCCESS) {
        pc.initialDataSize = 0;
        VK_CHECK(vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache));
    }
    free(data);
    size_t now = 0;  // (what a save would write now: unchanged, nothing to save)
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &now, NULL) == VK_SUCCESS) pc_saved_size = now;
}

void vk_pipeline_cache_save(void) {  // any thread: one save at a time
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    size_t sz = 0;
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, NULL) == VK_SUCCESS && sz && sz != pc_saved_size) {
        void *data = malloc(sz);
        if (data && vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, data) == VK_SUCCESS) {
            mkdir("cache", 0755);
            FILE *f = fopen("cache/vk_pipelines.bin.tmp", "wb");
            if (f) {
                bool ok = fwrite(data, 1, sz, f) == sz;
                ok = fclose(f) == 0 && ok;
                if (ok && plat_replace_file("cache/vk_pipelines.bin.tmp", "cache/vk_pipelines.bin")) {
                    LOG("[vk] pipeline cache saved: %.1f MB (was %.1f)\n", sz / 1048576.0, pc_saved_size / 1048576.0);
                    pc_saved_size = sz;
                }
            }
        }
        free(data);
    }
    pthread_mutex_unlock(&lock);
}

// Saved once the builds have gone quiet, not only at exit: a crash or a power cut lost a whole session's
static void *pc_saver(void *arg) {
    (void)arg;
    plat_thread_background();
    uint64_t last = plat_now_ns();
    const uint64_t s = 1000000000ull;
    for (;;) {
        plat_sleep_until_ns(plat_now_ns() + 2 * s);
        uint64_t now = plat_now_ns(), built = atomic_load(&vk_last_build_ns);
        if (built > last && ((now - built > 5 * s && now - last > 60 * s) || now - last > 900 * s)) {
            vk_pipeline_cache_save();
            last = now;
        }
    }
    return NULL;
}

// ================================================================== helpers
uint32_t vk_mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags prefer) {
    uint32_t any = UINT32_MAX;
    for (uint32_t i = 0; i < g_vk.mem.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = g_vk.mem.memoryTypes[i].propertyFlags;
        if (!(bits >> i & 1) || (f & want) != want) continue;
        if ((f & prefer) == prefer) return i;
        if (any == UINT32_MAX) any = i;
    }
    return any;
}

VkHostBuf vk_host_buffer(uint64_t size, VkBufferUsageFlags usage, bool cached) {
    VkHostBuf b = {.size = size};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
    VK_CHECK(vkCreateBuffer(g_vk.dev, &bi, NULL, &b.buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_vk.dev, b.buf, &mr);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                               .memoryTypeIndex = vk_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                                              cached ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0)};
    VK_CHECK(vkAllocateMemory(g_vk.dev, &ai, NULL, &b.mem));
    VK_CHECK(vkBindBufferMemory(g_vk.dev, b.buf, b.mem, 0));
    VK_CHECK(vkMapMemory(g_vk.dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.ptr));
    return b;
}
void vk_host_buffer_free(VkHostBuf *b) {
    if (b->buf) vkDestroyBuffer(g_vk.dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(g_vk.dev, b->mem, NULL);
    *b = (VkHostBuf){0};
}

VkShaderModule vk_glsl(const char *src, bool fragment, const char *name) {
    shaderc_compiler_t c = shaderc_compiler_initialize();
    shaderc_compile_options_t o = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_1);
    shaderc_compilation_result_t r = shaderc_compile_into_spv(c, src, strlen(src), fragment ? shaderc_fragment_shader : shaderc_vertex_shader,
                                                              name, "main", o);
    if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success)
        FATAL("built-in shader %s: %s\n", name, shaderc_result_get_error_message(r));
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = shaderc_result_get_length(r),
                                   .pCode = (const uint32_t *)shaderc_result_get_bytes(r)};
    VkShaderModule m;
    VK_CHECK(vkCreateShaderModule(g_vk.dev, &ci, NULL, &m));
    shaderc_result_release(r);
    shaderc_compile_options_release(o);
    shaderc_compiler_release(c);
    return m;
}

VkSampler vk_linear_sampler(void) {
    static VkSampler s;
    if (!s) {
        VkSamplerCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0};
        VK_CHECK(vkCreateSampler(g_vk.dev, &ci, NULL, &s));
    }
    return s;
}

// (its own pool: the start screen's thread and the game's present thread both use it, one at a time)
static pthread_mutex_t once_lock = PTHREAD_MUTEX_INITIALIZER;
static VkCommandPool once_pool;
VkCommandBuffer vk_once_begin(void) {
    pthread_mutex_lock(&once_lock);
    if (!once_pool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, .queueFamilyIndex = g_vk.qfam};
        VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &once_pool));
    }
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = once_pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb;
    VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, &cb));
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(cb, &bi));
    return cb;
}
void vk_once_end(VkCommandBuffer cb) {
    VK_CHECK(vkEndCommandBuffer(cb));
    static VkFence fence;
    if (!fence) {
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK_CHECK(vkCreateFence(g_vk.dev, &fi, NULL, &fence));
    }
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    vk_queue_lock();
    VkResult r = vkQueueSubmit(g_vk.queue, 1, &si, fence);
    vk_queue_unlock();
    VK_CHECK(r);
    VK_CHECK(vkWaitForFences(g_vk.dev, 1, &fence, VK_TRUE, UINT64_MAX));
    vkResetFences(g_vk.dev, 1, &fence);
    vkFreeCommandBuffers(g_vk.dev, once_pool, 1, &cb);
    pthread_mutex_unlock(&once_lock);
}

void vk_image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, .oldLayout = from, .newLayout = to,
                              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

// ================================================================== swapchain
static VkPresentModeKHR present_mode(void) {
    // (as the sibling ports: Mailbox by default - with FIFO the game's fence waits follow the display)
    const char *e = getenv("LARECOMP_VK_PRESENT");
    VkPresentModeKHR want = VK_PRESENT_MODE_MAILBOX_KHR, then = VK_PRESENT_MODE_FIFO_KHR;
    if (e) want = !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                                                         : VK_PRESENT_MODE_FIFO_KHR;
    else if (g_settings.vsync_mode == VSYNC_IMMEDIATE) want = VK_PRESENT_MODE_IMMEDIATE_KHR, then = VK_PRESENT_MODE_MAILBOX_KHR;
    else if (g_settings.vsync_mode == VSYNC_FIFO) want = VK_PRESENT_MODE_FIFO_KHR;
    else if (g_settings.vsync_mode == VSYNC_FIFO_RELAXED) want = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    VkPresentModeKHR m[16];
    uint32_t n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, m);
    bool has_want = false, has_then = false;
    for (uint32_t i = 0; i < n; i++) has_want |= m[i] == want, has_then |= m[i] == then;
    VkPresentModeKHR got = has_want ? want : has_then ? then : VK_PRESENT_MODE_FIFO_KHR;
    static int logged = -1;
    if ((int)got != logged) {
        static const char *const name[] = {"immediate", "mailbox", "fifo", "fifo relaxed"};
        LOG("[vk] present mode %s\n", got < 4 ? name[got] : "other");
        logged = (int)got;
    }
    return got;
}
static int sc_vsync = -1;

static void make_pass(VkFormat fmt) {
    static VkFormat made;
    if (g_vk.pass && made == fmt) return;
    // (a surface's format doesn't change in practice; the old pass is left: ImGui's pipelines were made with it)
    VkAttachmentDescription a = {.format = fmt, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                 .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                 .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                 .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &ref};
    VkSubpassDependency dep = {.srcSubpass = VK_SUBPASS_EXTERNAL, .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
    VkRenderPassCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &a,
                                 .subpassCount = 1, .pSubpasses = &sp, .dependencyCount = 1, .pDependencies = &dep};
    VK_CHECK(vkCreateRenderPass(g_vk.dev, &ci, NULL, &g_vk.pass));
    made = fmt;
}

static void create_swapchain(void) {  // (the device idle)
    sc_vsync = g_settings.vsync_mode;
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps));
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)w, (uint32_t)h};
    if (!ext.width || !ext.height) return;  // minimized
    VkSurfaceFormatKHR fmts[64];
    uint32_t nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts);
    VkSurfaceFormatKHR sf = fmts[0];  // scanout shows the bytes the game wrote: a UNORM swapchain
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    {   // HDR: where the display has it switched on (from the start on: the pipelines are made for one or the other)
        static int hdr = -1;
        static bool any;
        if (hdr < 0) {
            const char *e = getenv("LARECOMP_HDR");  // (test) 1: whatever the display says; 2: into an ordinary 10-bit window too
            any = e && atoi(e) == 2;
            const SDL_DisplayID d = SDL_GetDisplayForWindow(window);
            const bool on = d && SDL_GetBooleanProperty(SDL_GetDisplayProperties(d), SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
            bool offered = false;
            for (uint32_t i = 0; i < nf; i++) offered |= any || fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT;
            hdr = (g_settings.hdr || e) && g_vk.colorspaces && offered && (on || e);
            if (g_settings.hdr || e) LOG("[hdr] %s (the display has it %s, the driver %s)\n", hdr ? "on" : "off", on ? "on" : "off", offered ? "offers it" : "doesn't offer it");
        }
        for (uint32_t i = 0; i < nf && hdr; i++)
            if ((any || fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) && (fmts[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || fmts[i].format == VK_FORMAT_A2R10G10B10_UNORM_PACK32)) {
                sf = fmts[i], g_vk.hdr = true;
                break;
            }
    }
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;
    VkSwapchainKHR old = g_vk.swapchain;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_vk.surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = present_mode(), .clipped = VK_TRUE, .oldSwapchain = old};
    VK_CHECK(vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &g_vk.swapchain));
    for (uint32_t i = 0; i < g_vk.sc_count; i++) {
        vkDestroyFramebuffer(g_vk.dev, g_vk.sc_fbs[i], NULL);
        vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    }
    if (old) vkDestroySwapchainKHR(g_vk.dev, old, NULL);
    make_pass(g_vk.hdr ? vk_hdr_format() : sf.format);
    if (g_vk.hdr) vk_hdr_window(sf.format, ext.width, ext.height), vk_hdr_metadata();
    g_vk.sc_format = sf.format;
    g_vk.sc_extent = ext;
    g_vk.sc_count = 8;
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &g_vk.sc_count, g_vk.sc_images);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_vk.sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sf.format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &g_vk.sc_views[i]));
        VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = g_vk.hdr ? vk_hdr_out_pass() : g_vk.pass, .attachmentCount = 1,
                                      .pAttachments = &g_vk.sc_views[i], .width = ext.width, .height = ext.height, .layers = 1};
        VK_CHECK(vkCreateFramebuffer(g_vk.dev, &fi, NULL, &g_vk.sc_fbs[i]));
    }
    LOG("[vk] window %ux%u, %u images\n", ext.width, ext.height, g_vk.sc_count);
}
static void recreate_swapchain(void) {
    vk_idle();
    create_swapchain();
}

// ================================================================== frames (start screen and game)
#define FRAMES 3
typedef struct { VkCommandBuffer cb; VkFence fence; VkSemaphore acquired; bool busy; } Slot;
static Slot slots[FRAMES];
static VkSemaphore done_sem[8];  // per window image: its present waits for it
static int cur_slot;
static struct {
    bool ok;
    uint32_t image;
    VkSemaphore waits[8];
    uint32_t nwaits;
} frame;
extern __thread uint64_t g_blocked_ns;  // kernel.c: this thread's time blocked (the display's waits count as idle)

static VkSemaphore binary_semaphore(void) {
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s;
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &s));
    return s;
}

// The next window image and a command buffer to record into. false: nothing to draw into (a minimized window).
bool vk_frame_acquire(void) {
    frame.ok = false;
    frame.nwaits = 0;
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (!w || !h) return false;
    if (!g_vk.swapchain || (uint32_t)w != g_vk.sc_extent.width || (uint32_t)h != g_vk.sc_extent.height || sc_vsync != g_settings.vsync_mode)
        recreate_swapchain();
    if (!g_vk.swapchain) return false;
    cur_slot = (cur_slot + 1) % FRAMES;
    Slot *s = &slots[cur_slot];
    if (!s->cb) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_vk.pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, &s->cb));
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK_CHECK(vkCreateFence(g_vk.dev, &fi, NULL, &s->fence));
        s->acquired = binary_semaphore();
    }
    if (s->busy) {
        VK_CHECK(vkWaitForFences(g_vk.dev, 1, &s->fence, VK_TRUE, UINT64_MAX));
        vkResetFences(g_vk.dev, 1, &s->fence);
        s->busy = false;
    }
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, s->acquired, VK_NULL_HANDLE, &frame.image);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain();
        r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, s->acquired, VK_NULL_HANDLE, &frame.image);
    }
    g_blocked_ns += SDL_GetTicksNS() - t0;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {  // (a sleeping / locked screen: every frame - logged now and then)
        static uint64_t nfail;
        if (nfail++ % 600 < 3) LOG("[vk] acquire failed: %d (%llu times)\n", r, (unsigned long long)nfail);
        return false;
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(s->cb, &bi));
    frame.ok = true;
    return true;
}

void *vk_frame_cmd(void) { return (void *)slots[cur_slot].cb; }

void vk_frame_pass(const float clear[4]) {
    VkCommandBuffer cb = slots[cur_slot].cb;
    VkClearValue cv = {.color.float32 = {clear[0], clear[1], clear[2], clear[3]}};
    VkRenderPassBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = g_vk.pass,
                                .framebuffer = g_vk.hdr ? vk_hdr_framebuffer() : g_vk.sc_fbs[frame.image], .renderArea = {{0, 0}, g_vk.sc_extent},
                                .clearValueCount = 1, .pClearValues = &cv};
    vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
}

bool vk_frame_begin(const float clear[4]) {
    if (!vk_frame_acquire()) return false;
    vk_frame_pass(clear);
    return true;
}

void vk_frame_wait_for(const VkSemaphore *sems, uint32_t n) {
    for (uint32_t i = 0; i < n && frame.nwaits < 7; i++) frame.waits[frame.nwaits++] = sems[i];
}

void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_ABGR8888, (void *)rgba, (int)w * 4);
    if (!s || !SDL_SavePNG(s, path)) LOG("[vk] saving %s failed: %s\n", path, SDL_GetError());
    else LOG("[vk] saved %s (%ux%u)\n", path, w, h);
    SDL_DestroySurface(s);
}

void vk_frame_end(const char *shot_path) {
    if (!frame.ok) return;
    frame.ok = false;
    Slot *s = &slots[cur_slot];
    VkCommandBuffer cb = s->cb;
    vkCmdEndRenderPass(cb);
    if (g_vk.hdr) vk_hdr_finish(cb, g_vk.sc_fbs[frame.image]);
    VkImage img = g_vk.sc_images[frame.image];
    uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
    VkHostBuf shot = {0};
    if (shot_path) {
        shot = vk_host_buffer((uint64_t)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        vk_image_barrier(cb, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy rg = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot.buf, 1, &rg);
        vk_image_barrier(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    } else {
        vk_image_barrier(cb, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    VK_CHECK(vkEndCommandBuffer(cb));
    if (!done_sem[frame.image]) done_sem[frame.image] = binary_semaphore();
    VkPipelineStageFlags stages[8];
    frame.waits[frame.nwaits++] = s->acquired;
    for (uint32_t i = 0; i < frame.nwaits; i++) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = frame.nwaits, .pWaitSemaphores = frame.waits,
                       .pWaitDstStageMask = stages, .commandBufferCount = 1, .pCommandBuffers = &cb, .signalSemaphoreCount = 1,
                       .pSignalSemaphores = &done_sem[frame.image]};
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done_sem[frame.image],
                           .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &frame.image};
    vk_queue_lock();
    VkResult sr = vkQueueSubmit(g_vk.queue, 1, &si, s->fence);
    if (sr != VK_SUCCESS) { vk_queue_unlock(); VK_CHECK(sr); }
    s->busy = true;
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = vkQueuePresentKHR(g_vk.queue, &pi);
    g_blocked_ns += SDL_GetTicksNS() - t0;
    vk_queue_unlock();
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) recreate_swapchain();
    if (shot_path) {
        VK_CHECK(vkWaitForFences(g_vk.dev, 1, &s->fence, VK_TRUE, UINT64_MAX));
        uint8_t *px = shot.ptr;
        bool bgr = g_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM || g_vk.sc_format == VK_FORMAT_B8G8R8A8_SRGB;
        if (g_vk.hdr) vk_hdr_to_png(px, (uint64_t)w * h);
        else for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
            if (bgr) { uint8_t t = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = t; }
            px[i * 4 + 3] = 255;
        }
        vk_save_png(shot_path, px, w, h);
        vk_host_buffer_free(&shot);
    }
}

// ================================================================== UI thread
// exit() from any thread: let the GPU finish, keep the pipeline cache, then end the process without the DLL
// teardown (driver / validation-layer threads can stall it for minutes while the game's threads still run).
// (test) LARECOMP_EXIT_WAIT=<ms>: the game goes on that long first, as a slow exit would let it.
static void quick_exit_handler(void) {
    const char *wait = getenv("LARECOMP_EXIT_WAIT");
    if (wait) plat_sleep_until_ns(plat_now_ns() + (uint64_t)atoi(wait) * 1000000ull);
    if (g_vk.dev) {
        vk_idle();
        vk_pipeline_cache_save();
    }
    log_finish("the program ended");  // (the session log's last line: this ends the process before log.c's own)
    fflush(stdout);
    fflush(stderr);
    plat_terminate();
}
// Quitting while the game runs (runtime/rt.h): the same, without exit() first. exit() runs the handlers registered
// after this one's, and with them the destructors of what libraries loaded since: on a Steam Deck, gamescope's Vulkan
// layer lost its state while the game's render thread was in vkAcquireNextImageKHR, which crashed Galaxy 2 as it closed
// (2026-12-15). Nothing else registered needs running then (the log's end is written here).
void app_quit(void) {
    quick_exit_handler();
    abort();  // (plat_terminate has ended the process)
}

void ui_window_init(void) {
    if (window) return;
    atexit(quick_exit_handler);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    settings_load();
    { extern void ra_start(void); ra_start(); }  // (RetroAchievements: runtime/retroach.c)
    if (g_settings.steam_controller_direct) SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAM, "1");
    extern bool input_leave_pads(void);  // (runtime/hle/input.c: test runs open no controller)
    if (!SDL_Init(SDL_INIT_VIDEO | (input_leave_pads() ? 0 : SDL_INIT_GAMEPAD))) FATAL("SDL_Init: %s\n", SDL_GetError());
    int win_w = 1280, win_h = 720;
    if (getenv("LARECOMP_WINDOW")) sscanf(getenv("LARECOMP_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (getenv("LARECOMP_HIDDEN")) wflags |= SDL_WINDOW_HIDDEN;
    {   // scripted test runs open without taking the keyboard focus from whatever the player is doing
        const char *v = getenv("LARECOMP_NO_USER_INPUT");
        bool scripted = v ? atoi(v) != 0 : (getenv("LARECOMP_INPUT") || getenv("LARECOMP_HOST_INPUT") || getenv("LARECOMP_BIND_TEST"));
        if (scripted) SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    }
    window = SDL_CreateWindow(PROJECT_NAME, win_w, win_h, wflags);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    rt_window_icon(window);
    // the Fullscreen setting applies from the start screen on (not only once the game runs); test windows stay windows
    if (g_settings.fullscreen && !getenv("LARECOMP_WINDOW") && !getenv("LARECOMP_HIDDEN")) SDL_SetWindowFullscreen(window, true);
    create_instance();
    if (!SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) FATAL("SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
    pick_device();
    create_device();
    pipeline_cache_load();
    create_swapchain();
    pthread_t t;
    pthread_create(&t, NULL, pc_saver, NULL);
    pthread_detach(t);
}

SDL_Window *ui_window(void) { return window; }

void backend_init(void) {
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
}

void ui_run(void) {
    ui_window_init();
    atomic_store(&ui_ready, true);
    for (;;) {
        SDL_Event e;
        // the events waiting, then the rest of the loop: a pad streaming events (the Steam Deck's controller) kept a
        // wait-until-quiet loop from ever ending
        int nev = 0;
        static int nslow;
        uint64_t t0 = SDL_GetTicksNS();
        bool got = SDL_WaitEventTimeout(&e, 16);
        uint64_t t1 = SDL_GetTicksNS();
        if (t1 - t0 > 100000000ull && nslow++ < 40)
            LOG("[slow] event loop: SDL took %llu ms to give the next event\n", (unsigned long long)((t1 - t0) / 1000000));
        if (got) do {
            if (e.type == SDL_EVENT_QUIT) {
                LOG("window closed\n");
                app_quit();
            }
            if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
                LOG("[window] focus %s (frame %llu)\n", e.type == SDL_EVENT_WINDOW_FOCUS_LOST ? "lost" : "gained",
                    (unsigned long long)renderer_present_count());
            if (input_user_blocked(&e)) continue;  // scripted test runs: the real keyboard / mouse / pads do nothing
            extern void input_pointer_event(const SDL_Event *e);
            input_pointer_event(&e);  // (runtime/hle/input.c: the pointer hidden while a controller is played with)
            if (menu_handle_event(&e)) continue;
            input_handle_event(&e);
        } while (++nev < 256 && SDL_PollEvent(&e));
        extern void input_rumble_pump(void);
        input_rumble_pump();
        menu_apply_window_requests(window);
        extern void input_mouse_frame(SDL_Window *w);
        input_mouse_frame(window);
    }
}
