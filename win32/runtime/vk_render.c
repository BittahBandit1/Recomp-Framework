// Native Vulkan renderer: the mtl_render.h API (the D3D9 layer d3d9_mtl.cpp drives it) on Vulkan 1.3, for hosts
// without Metal (Android, Linux). No translation layers: the game's SM1-3 shaders become SPIR-V once (sm3spv.cpp,
// cached in <data dir>/shader_cache_vk) and draw directly.
//
// Values passed in are Metal's (mtl_render.h): pixel/vertex formats, blend factors, sampler modes are mapped here.
// Differences from the Metal backend:
//   - Vertex, index and constant data are copied from the guest window into a per-frame ring buffer for each draw
//     (Metal wraps the guest window as one buffer; Vulkan can't import host memory on most mobile drivers).
//   - D3D9's y-up clip space: negative viewport height.
//   - BC1-5 textures are decoded to RGBA8/R8/RG8 on upload when the GPU has no BC support (mobile GPUs).
//   - Integer vertex formats and D3DCOLOR are bound as the normalized RGBA formats every GPU has and fixed up in the
//     vertex shader through push constants (sm3spv.cpp: scale per input, BGRA swizzle bit).
//   - MetalFX, MSAA, FXAA, speculative pipelines and the look-ahead pass are not implemented (stubs).
// Images keep one layout for all their subresources; passes use dynamic rendering. Barriers are conservative.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
#include <dlfcn.h>
#include "mtl_render.h"

void rt_log(const char *fmt, ...);
void rt_fatal(const char *fmt, ...);
extern char rt_data_dir[1024];
extern void (*rt_guest_window_hook)(void *base, uint64_t size);
// host glue (sdl32.c)
const char *const *rt_sdl_vulkan_extensions(void);
int rt_sdl_vulkan_surface(void *win, void *instance, uint64_t *surface);
void *rt_sdl_window_of(uint32_t hwnd);
void *rt_sdl_vk_loader(void);   // vkGetInstanceProcAddr
void rt_sdl_window_pixels(void *win, uint32_t *w, uint32_t *h);
uint32_t *sm3spv_convert(const uint32_t *tokens, uint32_t ntokens, uint32_t *nwords, Sm3ShaderInfo *out, char *err, size_t errlen);

#define FRAMES 3
#define RING (48u << 20)
#define NTEX 65536
#define NLAYOUT 4096
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define GPAGE_SHIFT 14

// ---------------- Vulkan entry points ----------------
#define VK_GLOBAL(X) X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties) X(vkEnumerateInstanceVersion)
#define VK_INSTANCE(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceFeatures2) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties) X(vkDestroySurfaceKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define VK_DEVICE(X) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkQueueSubmit) X(vkQueueWaitIdle) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) \
    X(vkBindBufferMemory) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreatePipelineCache) X(vkGetPipelineCacheData) X(vkCreateGraphicsPipelines) X(vkCreatePipelineLayout) \
    X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) X(vkCreateCommandPool) X(vkResetCommandPool) X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCreateFence) X(vkResetFences) X(vkWaitForFences) X(vkGetFenceStatus) \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) \
    X(vkCmdPipelineBarrier) X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCmdBeginRenderPass) \
    X(vkCmdEndRenderPass) X(vkCmdBindPipeline) X(vkCmdBindVertexBuffers2) \
    X(vkCmdBindIndexBuffer) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDraw) X(vkCmdDrawIndexed) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetBlendConstants) X(vkCmdSetStencilReference) X(vkCmdSetStencilCompareMask) \
    X(vkCmdSetStencilWriteMask) X(vkCmdSetDepthBias) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) \
    X(vkCmdSetPrimitiveTopology) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) \
    X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) X(vkCmdClearAttachments) X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkCmdClearColorImage)
#define DECL(f) static PFN_##f f;
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
VK_GLOBAL(DECL) VK_INSTANCE(DECL) VK_DEVICE(DECL)
#undef DECL

// ---------------- device ----------------
static VkInstance inst; static VkPhysicalDevice phys; static VkDevice dev; static VkQueue queue; static uint32_t qfam;
static VkPhysicalDeviceProperties props; static VkPhysicalDeviceMemoryProperties memprops;
static int active, has_bc, has_aniso, has_mirror_clamp, has_d32s8, has_fill_lines, has_clip;
static uint8_t *guest;   // the guest window (rt_guest_window_hook)
static VkDescriptorSetLayout set_layout[2]; static VkPipelineLayout pipe_layout;
static VkPipelineCache pcache;
static pthread_mutex_t tex_mu = PTHREAD_MUTEX_INITIALIZER, mem_mu = PTHREAD_MUTEX_INITIALIZER;
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static double t_gpu_wait, t_present, t_draw, t_sect[6];   // t_sect: parts of a draw (RT_VK_PROFILE)   // per-120-frame totals (ms): waiting for the GPU, acquire+present, in draws
#define VKCHECK(x) do { VkResult r_ = (x); if (r_ < 0) rt_fatal("[vk] %s failed: %d", #x, (int)r_); } while (0)

int mtlr_active(void) { return active; }
int mtlr_shadow(void) { return 0; }
extern uint32_t *vkr_page_frame;
static void guest_hook(void *base, uint64_t size) {
    (void)size; guest = base;
    if (!vkr_page_frame) vkr_page_frame = calloc((size_t)1 << (32 - GPAGE_SHIFT), sizeof *vkr_page_frame);
}

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}
static void create_device(void);
void mtlr_init(void) {
    rt_guest_window_hook = guest_hook;
    if (inst) return;
    // (mtlr_init runs before the host starts SDL: SDL's loader isn't there yet; the system's is the same library)
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)rt_sdl_vk_loader();
    if (!vkGetInstanceProcAddr) {
        static const char *libs[] = {"libvulkan.so", "libvulkan.so.1", "libvulkan.dylib", "libvulkan.1.dylib", "libMoltenVK.dylib"};
        for (unsigned i = 0; i < sizeof libs / sizeof *libs && !vkGetInstanceProcAddr; i++) {
            void *l = dlopen(libs[i], RTLD_NOW | RTLD_LOCAL);
            if (l) vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(l, "vkGetInstanceProcAddr");
        }
    }
    if (!vkGetInstanceProcAddr) { rt_log("[vk] no Vulkan loader"); return; }
#define LOADG(f) f = (PFN_##f)vkGetInstanceProcAddr(NULL, #f);
    VK_GLOBAL(LOADG)
#undef LOADG
    uint32_t ver = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion) vkEnumerateInstanceVersion(&ver);
    if (ver < VK_API_VERSION_1_1) { rt_log("[vk] Vulkan 1.1 needed, the loader has %u.%u", VK_VERSION_MAJOR(ver), VK_VERSION_MINOR(ver)); return; }
    const char *exts[24]; uint32_t nx = 0;
    const char *const *se = rt_sdl_vulkan_extensions();
    for (int i = 0; se && se[i] && nx < 16; i++) exts[nx++] = se[i];
    uint32_t ne = 0; vkEnumerateInstanceExtensionProperties(NULL, &ne, NULL);
    VkExtensionProperties *ie = calloc(ne ? ne : 1, sizeof *ie); vkEnumerateInstanceExtensionProperties(NULL, &ne, ie);
    {   // every window-system extension there is (the window, and so SDL's list, may not exist yet)
        static const char *wsi[] = {"VK_KHR_surface", "VK_KHR_android_surface", "VK_KHR_wayland_surface", "VK_KHR_xlib_surface",
                                    "VK_KHR_xcb_surface", "VK_EXT_metal_surface", "VK_KHR_win32_surface"};
        for (unsigned i = 0; i < sizeof wsi / sizeof *wsi; i++) {
            int have = 0; for (uint32_t j = 0; j < nx; j++) if (!strcmp(exts[j], wsi[i])) have = 1;
            if (!have && has_ext(ie, ne, wsi[i])) exts[nx++] = wsi[i];
        }
    }
    VkInstanceCreateFlags flags = 0;
    if (has_ext(ie, ne, "VK_KHR_portability_enumeration")) { exts[nx++] = "VK_KHR_portability_enumeration"; flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR; }
    free(ie);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "OpenHex", 1, "Recomp-Framework vk_render", 1, ver >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : ver};
    VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, flags, &app, 0, NULL, nx, exts};
    const char *layer = "VK_LAYER_KHRONOS_validation";
    if (getenv("RT_VK_VALIDATION")) { ci.enabledLayerCount = 1; ci.ppEnabledLayerNames = &layer; }
    VkResult r = vkCreateInstance(&ci, NULL, &inst);
    if (r != VK_SUCCESS) { rt_log("[vk] vkCreateInstance: %d", (int)r); inst = NULL; return; }
#define LOADI(f) f = (PFN_##f)vkGetInstanceProcAddr(inst, #f);
    VK_INSTANCE(LOADI)
#undef LOADI
    create_device();
}

static void create_device(void) {
    uint32_t n = 0; vkEnumeratePhysicalDevices(inst, &n, NULL);
    if (!n) { rt_log("[vk] no GPU"); return; }
    VkPhysicalDevice *pd = calloc(n, sizeof *pd); vkEnumeratePhysicalDevices(inst, &n, pd);
    phys = pd[0];
    for (uint32_t i = 0; i < n; i++) {   // prefer a real GPU over a software one
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { phys = pd[i]; break; }
    }
    free(pd);
    vkGetPhysicalDeviceProperties(phys, &props);
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);
    if (getenv("RT_VK_EXTS")) {   // what the driver offers (RT_VK_EXTS=1: for diagnosing support problems)
        uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(phys, NULL, &ne, NULL);
        VkExtensionProperties *de = calloc(ne ? ne : 1, sizeof *de); vkEnumerateDeviceExtensionProperties(phys, NULL, &ne, de);
        char line[600]; size_t o = 0; line[0] = 0;
        rt_log("[vk] %s: Vulkan %u.%u.%u, driver %08x, %u device extensions:", props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
               VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion), props.driverVersion, ne);
        for (uint32_t i = 0; i < ne; i++) {
            o += (size_t)snprintf(line + o, sizeof line - o, "%s ", de[i].extensionName);
            if (o > 480 || i + 1 == ne) { rt_log("[vk]   %s", line); o = 0; line[0] = 0; }
        }
        free(de);
    }
    if (props.apiVersion < VK_API_VERSION_1_1) { rt_log("[vk] %s: Vulkan 1.1 needed", props.deviceName); return; }
    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp); vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qp);
    qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfam = i; break; }
    free(qp);
    if (qfam == UINT32_MAX) { rt_log("[vk] no graphics queue"); return; }

    // What the converted shaders need (sm3spv.cpp: SPIR-V 1.4, Vulkan memory model, buffer device addresses, demote,
    // half floats; std430 constant buffers) and the renderer (extended dynamic state). Vulkan 1.3 has all of it; on
    // 1.1 and 1.2 drivers (most phones) each comes from its extension.
    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(phys, NULL, &ne, NULL);
    VkExtensionProperties *de = calloc(ne ? ne : 1, sizeof *de); vkEnumerateDeviceExtensionProperties(phys, NULL, &ne, de);
    const char *dx[24]; uint32_t ndx = 0;
    dx[ndx++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    if (has_ext(de, ne, "VK_KHR_portability_subset")) dx[ndx++] = "VK_KHR_portability_subset";
    uint32_t api = props.apiVersion;
    if (getenv("RT_VK_AS_11") && api > VK_API_VERSION_1_1) api = VK_API_VERSION_1_1;   // testing: the extension path of 1.1 drivers
    const char *missing = NULL;
#define NEED(name, core) do { if (api < (core)) { if (has_ext(de, ne, name)) dx[ndx++] = name; else if (!missing) missing = name; } } while (0)
#define WANT(name, core) (api >= (core) || (has_ext(de, ne, name) && (dx[ndx++] = name, 1)))
    NEED("VK_KHR_shader_float_controls", VK_API_VERSION_1_2);
    NEED("VK_KHR_spirv_1_4", VK_API_VERSION_1_2);
    NEED("VK_KHR_vulkan_memory_model", VK_API_VERSION_1_2);
    NEED("VK_KHR_buffer_device_address", VK_API_VERSION_1_2);
    NEED("VK_KHR_uniform_buffer_standard_layout", VK_API_VERSION_1_2);
    NEED("VK_EXT_shader_demote_to_helper_invocation", VK_API_VERSION_1_3);
    NEED("VK_EXT_extended_dynamic_state", VK_API_VERSION_1_3);
    int f16_ext = WANT("VK_KHR_shader_float16_int8", VK_API_VERSION_1_2);
    has_mirror_clamp = api < VK_API_VERSION_1_2 && WANT("VK_KHR_sampler_mirror_clamp_to_edge", VK_API_VERSION_1_2);
#undef NEED
#undef WANT
    free(de);
    if (missing) { rt_log("[vk] %s: the driver lacks %s (RT_VK_EXTS=1 lists what it has)", props.deviceName, missing); return; }

    VkPhysicalDeviceFeatures2 f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkanMemoryModelFeatures fm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES};
    VkPhysicalDeviceBufferDeviceAddressFeatures fb = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, &fm};
    VkPhysicalDeviceShaderFloat16Int8Features fh = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, &fb};
    VkPhysicalDeviceUniformBufferStandardLayoutFeatures fu = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES, &fh};
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures fd = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES, &fu};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT fe = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, &fd};
    VkPhysicalDevice16BitStorageFeatures f16s = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES, api < VK_API_VERSION_1_3 ? (void *)&fe : (void *)&fd};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};   // (1.2+: for mirror clamp)
    if (!f16_ext) fh.pNext = &fb;
    f.pNext = &f16s;
    vkGetPhysicalDeviceFeatures2(phys, &f);
    if (api >= VK_API_VERSION_1_2) { VkPhysicalDeviceFeatures2 g = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12}; vkGetPhysicalDeviceFeatures2(phys, &g); }
    if (!fm.vulkanMemoryModel || !fb.bufferDeviceAddress || !fd.shaderDemoteToHelperInvocation || (api < VK_API_VERSION_1_3 && !fe.extendedDynamicState)) {
        rt_log("[vk] %s lacks a feature: memory model %d, device addresses %d, demote %d, dynamic state %d", props.deviceName,
               fm.vulkanMemoryModel, fb.bufferDeviceAddress, fd.shaderDemoteToHelperInvocation, fe.extendedDynamicState);
        return;
    }
    if (!fh.shaderFloat16) rt_log("[vk] warning: no shaderFloat16 (shaders that use half floats will fail)");
    has_bc = f.features.textureCompressionBC && !getenv("RT_VK_NO_BC");
    has_aniso = f.features.samplerAnisotropy; has_fill_lines = f.features.fillModeNonSolid; has_clip = f.features.shaderClipDistance;
    if (api >= VK_API_VERSION_1_2) has_mirror_clamp = f12.samplerMirrorClampToEdge;
    // enable: what was queried, minus what isn't wanted (the same structures, chained the same way)
    fb.bufferDeviceAddressCaptureReplay = fb.bufferDeviceAddressMultiDevice = 0;
    fm.vulkanMemoryModelAvailabilityVisibilityChains = 0;
    fh.shaderInt8 = 0;
    VkPhysicalDeviceFeatures base = f.features;
    memset(&f.features, 0, sizeof f.features);
    f.features.textureCompressionBC = (VkBool32)has_bc; f.features.samplerAnisotropy = (VkBool32)has_aniso;
    f.features.fillModeNonSolid = (VkBool32)has_fill_lines; f.features.shaderClipDistance = (VkBool32)has_clip;
    f.features.independentBlend = base.independentBlend; f.features.depthBiasClamp = base.depthBiasClamp;
    f.features.shaderInt16 = base.shaderInt16;
    if (api >= VK_API_VERSION_1_2 && has_mirror_clamp) {   // the 1.2 promotion turned the extension into this feature bit
        // (can't chain VkPhysicalDeviceVulkan12Features with the single structures above: without it, the mirror mode
        // isn't used)
        has_mirror_clamp = 0;
    }
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f, 0, 1, &qci, 0, NULL, ndx, dx, NULL};
    VkResult r = vkCreateDevice(phys, &dci, NULL, &dev);
    if (r != VK_SUCCESS) { rt_log("[vk] vkCreateDevice: %d", (int)r); dev = NULL; return; }
// (extended dynamic state: core in 1.3, VK_EXT_extended_dynamic_state before: the same functions with EXT)
#define LOADD(f) f = (PFN_##f)vkGetDeviceProcAddr(dev, #f); if (!f) f = (PFN_##f)vkGetDeviceProcAddr(dev, #f "EXT"); \
                 if (!f) f = (PFN_##f)vkGetDeviceProcAddr(dev, #f "KHR"); if (!f) rt_log("[vk] missing %s", #f);
    VK_DEVICE(LOADD)
#undef LOADD
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    {   VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
        has_d32s8 = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0; }

    // the binding model of sm3spv.cpp: set = stage; images 0-15, samplers 16-31, constant buffers 32-40
    for (int s = 0; s < 2; s++) {
        VkDescriptorSetLayoutBinding b[32 + SM3_CBV_COUNT]; int nb = 0;
        VkShaderStageFlags stg = s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        for (int i = 0; i < 16; i++) b[nb++] = (VkDescriptorSetLayoutBinding){(uint32_t)i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, stg, NULL};
        for (int i = 0; i < 16; i++) b[nb++] = (VkDescriptorSetLayoutBinding){16u + (uint32_t)i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, stg, NULL};
        for (int i = 0; i < SM3_CBV_COUNT; i++) b[nb++] = (VkDescriptorSetLayoutBinding){32u + (uint32_t)i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, stg, NULL};
        VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, (uint32_t)nb, b};
        VKCHECK(vkCreateDescriptorSetLayout(dev, &lci, NULL, &set_layout[s]));
    }
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 68};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 2, set_layout, 1, &pcr};
    VKCHECK(vkCreatePipelineLayout(dev, &plci, NULL, &pipe_layout));
    {   // pipeline cache from the last run
        char p[1100]; snprintf(p, sizeof p, "%s/pipelines_vk.bin", rt_data_dir);
        void *data = NULL; size_t sz = 0;
        FILE *fp = fopen(p, "rb");
        if (fp) { fseek(fp, 0, SEEK_END); sz = (size_t)ftell(fp); fseek(fp, 0, SEEK_SET); data = malloc(sz ? sz : 1); if (fread(data, 1, sz, fp) != sz) sz = 0; fclose(fp); }
        VkPipelineCacheCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, sz, data};
        if (vkCreatePipelineCache(dev, &pci, NULL, &pcache) != VK_SUCCESS) { pci.initialDataSize = 0; vkCreatePipelineCache(dev, &pci, NULL, &pcache); }
        free(data);
    }
    active = 1;
    rt_log("[vk] %s (Vulkan %u.%u.%u, driver %08x): BC %s, aniso %d, float16 %d, D32S8 %d, mirror clamp %d",
           props.deviceName, VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion),
           props.driverVersion, has_bc ? "yes" : "decoded on the CPU", has_aniso, (int)fh.shaderFloat16, has_d32s8, has_mirror_clamp);
}

// ---------------- memory ----------------
// Blocks of 64 MiB per memory type, first fit with a free list (textures come and go with levels; drivers allow only a
// few thousand allocations). Bigger requests get their own allocation.
#define BLOCK (64ull << 20)
typedef struct Range { VkDeviceSize off, size; struct Range *next; } Range;
typedef struct Block { VkDeviceMemory mem; uint32_t type; void *map; Range *free; struct Block *next; } Block;
typedef struct { Block *b; VkDeviceMemory mem; VkDeviceSize off, size; void *map; } Alloc;
static Block *blocks;
static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}
static int mem_alloc(VkMemoryRequirements req, VkMemoryPropertyFlags want, Alloc *a) {
    uint32_t t = mem_type(req.memoryTypeBits, want);
    if (t == UINT32_MAX && (want & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) t = mem_type(req.memoryTypeBits, want & ~VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t == UINT32_MAX) return 0;
    int host = (memprops.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    memset(a, 0, sizeof *a);
    if (req.size > BLOCK / 2) {
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, t};
        if (vkAllocateMemory(dev, &ai, NULL, &a->mem) != VK_SUCCESS) return 0;
        a->size = req.size;
        if (host) vkMapMemory(dev, a->mem, 0, VK_WHOLE_SIZE, 0, &a->map);
        return 1;
    }
    pthread_mutex_lock(&mem_mu);
    for (int pass = 0; pass < 2; pass++) {
        for (Block *b = blocks; b; b = b->next) {
            if (b->type != t) continue;
            for (Range **pr = &b->free; *pr; pr = &(*pr)->next) {
                Range *r = *pr;
                VkDeviceSize o = (r->off + req.alignment - 1) / req.alignment * req.alignment;
                if (o + req.size > r->off + r->size) continue;
                // split: [r->off, o) stays free, [o + size, end) stays free
                VkDeviceSize end = r->off + r->size;
                if (o > r->off) {
                    r->size = o - r->off;
                    if (end > o + req.size) { Range *n = malloc(sizeof *n); n->off = o + req.size; n->size = end - n->off; n->next = r->next; r->next = n; }
                } else if (end > o + req.size) { r->off = o + req.size; r->size = end - r->off; }
                else { *pr = r->next; free(r); }
                a->b = b; a->mem = b->mem; a->off = o; a->size = req.size; a->map = b->map ? (uint8_t *)b->map + o : NULL;
                pthread_mutex_unlock(&mem_mu);
                return 1;
            }
        }
        if (pass) break;
        Block *b = calloc(1, sizeof *b);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, BLOCK, t};
        if (vkAllocateMemory(dev, &ai, NULL, &b->mem) != VK_SUCCESS) { free(b); break; }
        b->type = t;
        if (host) vkMapMemory(dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map);
        b->free = calloc(1, sizeof *b->free); b->free->size = BLOCK;
        b->next = blocks; blocks = b;
    }
    pthread_mutex_unlock(&mem_mu);
    return 0;
}
static void mem_free(Alloc *a) {
    if (!a->mem) return;
    if (!a->b) { vkFreeMemory(dev, a->mem, NULL); memset(a, 0, sizeof *a); return; }
    pthread_mutex_lock(&mem_mu);
    Range **pr = &a->b->free;
    while (*pr && (*pr)->off < a->off) pr = &(*pr)->next;
    Range *n = malloc(sizeof *n); n->off = a->off; n->size = a->size; n->next = *pr; *pr = n;
    if (n->next && n->off + n->size == n->next->off) { Range *x = n->next; n->size += x->size; n->next = x->next; free(x); }   // merge after
    for (Range *p = a->b->free; p && p != n; p = p->next)   // merge before
        if (p->next == n && p->off + p->size == n->off) { p->size += n->size; p->next = n->next; free(n); break; }
    pthread_mutex_unlock(&mem_mu);
    memset(a, 0, sizeof *a);
}

// ---------------- formats ----------------
typedef struct { VkFormat vk, srgb; uint8_t bytes, block, aspect; } Fmt;   // aspect: 1 color 2 depth 6 depth+stencil
static Fmt fmt_of(uint32_t f) {
    switch (f) {
    case MTLR_PF_A8: case MTLR_PF_R8: return (Fmt){VK_FORMAT_R8_UNORM, 0, 1, 1, 1};
    case MTLR_PF_R16: return (Fmt){VK_FORMAT_R16_UNORM, 0, 2, 1, 1};
    case MTLR_PF_R16F: return (Fmt){VK_FORMAT_R16_SFLOAT, 0, 2, 1, 1};
    case MTLR_PF_RG8: return (Fmt){VK_FORMAT_R8G8_UNORM, 0, 2, 1, 1};
    case MTLR_PF_B5G6R5: return (Fmt){VK_FORMAT_R5G6B5_UNORM_PACK16, 0, 2, 1, 1};
    case MTLR_PF_A1BGR5: return (Fmt){VK_FORMAT_R5G5B5A1_UNORM_PACK16, 0, 2, 1, 1};
    case MTLR_PF_ABGR4: return (Fmt){VK_FORMAT_R4G4B4A4_UNORM_PACK16, 0, 2, 1, 1};
    case MTLR_PF_BGR5A1: return (Fmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16, 0, 2, 1, 1};
    case MTLR_PF_R32F: return (Fmt){VK_FORMAT_R32_SFLOAT, 0, 4, 1, 1};
    case MTLR_PF_RG16: return (Fmt){VK_FORMAT_R16G16_UNORM, 0, 4, 1, 1};
    case MTLR_PF_RG16F: return (Fmt){VK_FORMAT_R16G16_SFLOAT, 0, 4, 1, 1};
    case MTLR_PF_RGBA8: return (Fmt){VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, 4, 1, 1};
    case MTLR_PF_BGRA8: return (Fmt){VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, 4, 1, 1};
    case MTLR_PF_RGB10A2: return (Fmt){VK_FORMAT_A2B10G10R10_UNORM_PACK32, 0, 4, 1, 1};
    case MTLR_PF_RG32F: return (Fmt){VK_FORMAT_R32G32_SFLOAT, 0, 8, 1, 1};
    case MTLR_PF_RGBA16: return (Fmt){VK_FORMAT_R16G16B16A16_UNORM, 0, 8, 1, 1};
    case MTLR_PF_RGBA16F: return (Fmt){VK_FORMAT_R16G16B16A16_SFLOAT, 0, 8, 1, 1};
    case MTLR_PF_RGBA32F: return (Fmt){VK_FORMAT_R32G32B32A32_SFLOAT, 0, 16, 1, 1};
    case MTLR_PF_BC1: return (Fmt){VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK, 8, 4, 1};
    case MTLR_PF_BC2: return (Fmt){VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC2_SRGB_BLOCK, 16, 4, 1};
    case MTLR_PF_BC3: return (Fmt){VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK, 16, 4, 1};
    case MTLR_PF_BC4: return (Fmt){VK_FORMAT_BC4_UNORM_BLOCK, 0, 8, 4, 1};
    case MTLR_PF_BC5: return (Fmt){VK_FORMAT_BC5_UNORM_BLOCK, 0, 16, 4, 1};
    case MTLR_PF_D16: return (Fmt){VK_FORMAT_D16_UNORM, 0, 2, 1, 2};
    case MTLR_PF_D32F: return (Fmt){VK_FORMAT_D32_SFLOAT, 0, 4, 1, 2};
    case MTLR_PF_D32F_S8: return (Fmt){has_d32s8 ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D24_UNORM_S8_UINT, 0, 8, 1, 6};
    default: return (Fmt){VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, 4, 1, 1};
    }
}
static int is_bc(uint32_t f) { return f == MTLR_PF_BC1 || f == MTLR_PF_BC2 || f == MTLR_PF_BC3 || f == MTLR_PF_BC4 || f == MTLR_PF_BC5; }
// the format a BC texture is decoded to without BC support
static Fmt decoded_fmt(uint32_t f) {
    if (f == MTLR_PF_BC4) return (Fmt){VK_FORMAT_R8_UNORM, 0, 1, 1, 1};
    if (f == MTLR_PF_BC5) return (Fmt){VK_FORMAT_R8G8_UNORM, 0, 2, 1, 1};
    return (Fmt){VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, 4, 1, 1};
}

// ---------------- BC decoding (no BC on most mobile GPUs) ----------------
static void rgb565(uint16_t c, uint8_t *o) { o[0] = (uint8_t)(((c >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((c & 31) * 255 / 31); }
static void bc1_block(const uint8_t *b, uint8_t out[16][4], int opaque_only) {
    uint16_t c0 = (uint16_t)(b[0] | b[1] << 8), c1 = (uint16_t)(b[2] | b[3] << 8);
    uint8_t p[4][4]; rgb565(c0, p[0]); rgb565(c1, p[1]); p[0][3] = p[1][3] = 255;
    if (c0 > c1 || opaque_only) {
        for (int i = 0; i < 3; i++) { p[2][i] = (uint8_t)((2 * p[0][i] + p[1][i]) / 3); p[3][i] = (uint8_t)((p[0][i] + 2 * p[1][i]) / 3); }
        p[2][3] = p[3][3] = 255;
    } else {
        for (int i = 0; i < 3; i++) { p[2][i] = (uint8_t)((p[0][i] + p[1][i]) / 2); p[3][i] = 0; }
        p[2][3] = 255; p[3][3] = 0;
    }
    uint32_t bits = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
    for (int i = 0; i < 16; i++) memcpy(out[i], p[(bits >> (2 * i)) & 3], 4);
}
static void bc4_block(const uint8_t *b, uint8_t out[16]) {
    uint8_t v[8]; v[0] = b[0]; v[1] = b[1];
    if (v[0] > v[1]) for (int i = 1; i < 7; i++) v[i + 1] = (uint8_t)(((7 - i) * v[0] + i * v[1]) / 7);
    else { for (int i = 1; i < 5; i++) v[i + 1] = (uint8_t)(((5 - i) * v[0] + i * v[1]) / 5); v[6] = 0; v[7] = 255; }
    uint64_t bits = 0; for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) out[i] = v[(bits >> (3 * i)) & 7];
}
// blocks (bw x bh of them, pitch bytes per block row) -> texels (w x h, tight)
static void bc_decode(uint32_t f, const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h, uint8_t *dst) {
    uint32_t bx = (w + 3) / 4, by = (h + 3) / 4, tb = f == MTLR_PF_BC4 ? 1 : f == MTLR_PF_BC5 ? 2 : 4;
    for (uint32_t y = 0; y < by; y++)
        for (uint32_t x = 0; x < bx; x++) {
            const uint8_t *b = src + y * pitch + x * (f == MTLR_PF_BC1 || f == MTLR_PF_BC4 ? 8 : 16);
            uint8_t px[16][4];
            if (f == MTLR_PF_BC1) bc1_block(b, px, 0);
            else if (f == MTLR_PF_BC2) { bc1_block(b + 8, px, 1); for (int i = 0; i < 16; i++) px[i][3] = (uint8_t)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17); }
            else if (f == MTLR_PF_BC3) { uint8_t a[16]; bc1_block(b + 8, px, 1); bc4_block(b, a); for (int i = 0; i < 16; i++) px[i][3] = a[i]; }
            else if (f == MTLR_PF_BC4) { uint8_t r[16]; bc4_block(b, r); for (int i = 0; i < 16; i++) px[i][0] = r[i]; }
            else { uint8_t r[16], g[16]; bc4_block(b, r); bc4_block(b + 8, g); for (int i = 0; i < 16; i++) { px[i][0] = r[i]; px[i][1] = g[i]; } }
            for (int i = 0; i < 16; i++) {
                uint32_t tx = x * 4 + (uint32_t)(i & 3), ty = y * 4 + (uint32_t)(i >> 2);
                if (tx < w && ty < h) memcpy(dst + ((size_t)ty * w + tx) * tb, px[i], tb);
            }
        }
}

// ---------------- textures ----------------
typedef struct { uint8_t level, face, srgb; VkImageView v; } TargetView;
typedef struct {
    VkImage img; Alloc mem; MtlTexDesc d; Fmt f;   // f: the image's real format (decoded for BC without support)
    int decoded, cube, layers;
    VkImageView sample, sample_srgb;
    TargetView tv[8]; int ntv;
    VkImageLayout layout;
    int live;
} Tex;
static Tex *texs; static uint32_t ntex;
static uint32_t free_tex[1024]; static int nfree_tex;   // handles of destroyed textures (reused once their frame is done)
static Tex *tget(MtlTex h) { return h && h < ntex && texs[h].live ? &texs[h] : NULL; }
static VkImageView make_view_asp(Tex *x, VkImageViewType type, VkFormat f, int base_level, int levels, int base_layer, int layers, int swz, VkImageAspectFlags asp);
static VkImageView make_view(Tex *x, VkImageViewType type, VkFormat f, int base_level, int levels, int base_layer, int layers, int swz) {
    return make_view_asp(x, type, f, base_level, levels, base_layer, layers, swz, x->f.aspect == 1 ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT);
}
static VkImageView make_view_asp(Tex *x, VkImageViewType type, VkFormat f, int base_level, int levels, int base_layer, int layers, int swz, VkImageAspectFlags asp) {
    static const VkComponentSwizzle S[5][4] = {
        {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A},
        {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_ONE},
        {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE},
        {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G},
        {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R},
    };
    int s = swz >= 0 && swz < 5 ? swz : 0;
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, x->img, type, f,
        {S[s][0], S[s][1], S[s][2], S[s][3]},
        {asp, (uint32_t)base_level, (uint32_t)levels, (uint32_t)base_layer, (uint32_t)layers}};
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(dev, &ci, NULL, &v) != VK_SUCCESS) rt_log("[vk] image view (format %d) failed", (int)f);
    return v;
}
MtlTex mtlr_tex_create(const MtlTexDesc *d) {
    if (!active) return 0;
    Tex x; memset(&x, 0, sizeof x);
    x.d = *d;
    x.decoded = is_bc(d->format) && !has_bc;
    x.f = x.decoded ? decoded_fmt(d->format) : fmt_of(d->format);
    x.cube = d->type == MTLR_TEX_CUBE; x.layers = x.cube ? 6 : 1;
    int levels = d->levels ? d->levels : 1;
    VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (d->usage & MTLR_USE_TARGET) use |= x.f.aspect == 1 ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL,
        (x.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) | (x.f.srgb ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0),
        d->type == MTLR_TEX_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, x.f.vk,
        {d->width ? d->width : 1, d->height ? d->height : 1, d->type == MTLR_TEX_3D && d->depth ? d->depth : 1},
        (uint32_t)levels, (uint32_t)x.layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, use, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
        VK_IMAGE_LAYOUT_UNDEFINED};
    VkImageFormatListCreateInfo fl = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    VkFormat both[2] = {x.f.vk, x.f.srgb};
    if (x.f.srgb) { fl.viewFormatCount = 2; fl.pViewFormats = both; ci.pNext = &fl; }
    if (vkCreateImage(dev, &ci, NULL, &x.img) != VK_SUCCESS) { rt_log("[vk] texture %ux%u format %u failed", d->width, d->height, d->format); return 0; }
    VkMemoryRequirements req; vkGetImageMemoryRequirements(dev, x.img, &req);
    if (!mem_alloc(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &x.mem)) { rt_log("[vk] out of GPU memory (texture %ux%u)", d->width, d->height); vkDestroyImage(dev, x.img, NULL); return 0; }
    vkBindImageMemory(dev, x.img, x.mem.mem, x.mem.off);
    VkImageViewType vt = d->type == MTLR_TEX_3D ? VK_IMAGE_VIEW_TYPE_3D : x.cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    x.sample = make_view(&x, vt, x.f.vk, 0, levels, 0, x.layers, d->swizzle);
    x.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    x.live = 1;
    pthread_mutex_lock(&tex_mu);
    if (!texs) { texs = calloc(NTEX, sizeof *texs); ntex = 1; }
    uint32_t h;
    if (nfree_tex) h = free_tex[--nfree_tex];
    else { h = ntex++; if (h >= NTEX) rt_fatal("[vk] too many textures"); }
    texs[h] = x;
    pthread_mutex_unlock(&tex_mu);
    return h;
}
const MtlTexDesc *mtlr_tex_desc(MtlTex h) { Tex *x = tget(h); return x ? &x->d : NULL; }
void mtlr_tex_msaa_ok(MtlTex t) { (void)t; }
static VkImageView sample_view(Tex *x, int srgb) {
    if (srgb && x->f.srgb) {
        if (!x->sample_srgb) {
            VkImageViewType vt = x->d.type == MTLR_TEX_3D ? VK_IMAGE_VIEW_TYPE_3D : x->cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
            x->sample_srgb = make_view(x, vt, x->f.srgb, 0, x->d.levels ? x->d.levels : 1, 0, x->layers, x->d.swizzle);
        }
        return x->sample_srgb;
    }
    return x->sample;
}
static VkImageView target_view(Tex *x, const MtlTarget *t) {
    int srgb = t->srgb && x->f.srgb;
    for (int i = 0; i < x->ntv; i++) if (x->tv[i].level == t->level && x->tv[i].face == t->face && x->tv[i].srgb == srgb) return x->tv[i].v;
    VkImageView v = make_view_asp(x, VK_IMAGE_VIEW_TYPE_2D, srgb ? x->f.srgb : x->f.vk, t->level, 1, x->cube ? t->face : 0, 1, 0,
                                  x->f.aspect == 1 ? VK_IMAGE_ASPECT_COLOR_BIT : x->f.aspect == 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (x->ntv < 8) x->tv[x->ntv++] = (TargetView){t->level, t->face, (uint8_t)srgb, v};
    return v;
}

// work that must outlive the frame it was recorded in is released when that frame's slot comes round again
typedef struct { int kind; uint64_t a; Alloc mem; } Garbage;   // kind 0 image 1 view 2 buffer 3 texture handle 4 framebuffer
static void defer_free(int kind, uint64_t a, const Alloc *m);
static void fb_forget(VkImageView v);
static void geo_free_now(int arena, uint32_t off, uint32_t bytes);
void mtlr_tex_destroy(MtlTex h) {
    pthread_mutex_lock(&tex_mu);
    Tex *x = tget(h);
    if (x) {
        defer_free(1, (uint64_t)(uintptr_t)x->sample, NULL);
        if (x->sample_srgb) defer_free(1, (uint64_t)(uintptr_t)x->sample_srgb, NULL);
        for (int i = 0; i < x->ntv; i++) { fb_forget(x->tv[i].v); defer_free(1, (uint64_t)(uintptr_t)x->tv[i].v, NULL); }
        defer_free(0, (uint64_t)(uintptr_t)x->img, &x->mem);
        memset(x, 0, sizeof *x);
        defer_free(3, h, NULL);   // the handle is reused once this frame is done
    }
    pthread_mutex_unlock(&tex_mu);
}
uint32_t mtlr_tex_level_size(MtlTex h, int level, uint32_t *pitch, uint32_t *rows) {
    Tex *x = tget(h); if (!x) return 0;
    Fmt f = fmt_of(x->d.format);   // the caller's view: blocks for BC even when decoded
    uint32_t w = MAX(1u, x->d.width >> level), hh = MAX(1u, x->d.height >> level), dd = x->d.type == MTLR_TEX_3D ? MAX(1u, x->d.depth >> level) : 1;
    uint32_t bx = (w + f.block - 1) / f.block, by = (hh + f.block - 1) / f.block;
    if (pitch) *pitch = bx * f.bytes;
    if (rows) *rows = by;
    return bx * f.bytes * by * dd;
}
int mtlr_tex_texel_bytes(MtlTex h, int *block) { Tex *t = tget(h); Fmt f = fmt_of(t ? t->d.format : MTLR_PF_BGRA8); *block = f.block; return f.bytes; }

// uploads: copied now (any thread), recorded into the command stream on the render thread before the next pass
typedef struct { MtlTex tex; int face, level; int x, y, z, w, h, d; uint32_t pitch, slice; uint8_t *data; size_t bytes; } Upload;
static Upload *ups; static int nups, cups;
static pthread_mutex_t up_mu = PTHREAD_MUTEX_INITIALIZER;
static void queue_upload(MtlTex h, int face, int level, int x, int y, int z, int w, int hh, int dd, const void *data, uint32_t pitch, uint32_t slice) {
    Tex *t = tget(h); if (!t) return;
    Upload u = {h, face, level, x, y, z, w, hh, dd, pitch, slice, NULL, 0};
    if (t->decoded) {   // to texels now: tight rows of the decoded format
        uint32_t tb = t->f.bytes;
        u.bytes = (size_t)w * hh * dd * tb; u.data = malloc(u.bytes);
        for (int s = 0; s < dd; s++) bc_decode(t->d.format, (const uint8_t *)data + (size_t)s * slice, pitch, (uint32_t)w, (uint32_t)hh, u.data + (size_t)s * w * hh * tb);
        u.pitch = (uint32_t)w * tb; u.slice = u.pitch * (uint32_t)hh;
    } else {
        uint32_t rows = (uint32_t)(hh + t->f.block - 1) / t->f.block;
        u.bytes = dd > 1 ? (size_t)slice * dd : (size_t)pitch * rows; u.data = malloc(u.bytes);
        memcpy(u.data, data, u.bytes);
    }
    pthread_mutex_lock(&up_mu);
    if (nups == cups) { cups = cups ? cups * 2 : 256; ups = realloc(ups, sizeof *ups * (size_t)cups); }
    ups[nups++] = u;
    pthread_mutex_unlock(&up_mu);
}
void mtlr_tex_upload(MtlTex h, int face, int level, const void *data, uint32_t pitch, uint32_t slice) {
    Tex *x = tget(h); if (!x) return;
    int w = (int)MAX(1u, x->d.width >> level), hh = (int)MAX(1u, x->d.height >> level), dd = x->d.type == MTLR_TEX_3D ? (int)MAX(1u, x->d.depth >> level) : 1;
    uint32_t rows; mtlr_tex_level_size(h, level, NULL, &rows);
    queue_upload(h, x->d.type == MTLR_TEX_3D ? 0 : face, level, 0, 0, 0, w, hh, dd, data, pitch, x->d.type == MTLR_TEX_3D ? slice : pitch * rows);
}
void mtlr_tex_upload_rect(MtlTex h, int face, int level, int x, int y, int w, int hh, const void *data, uint32_t pitch) {
    Tex *t = tget(h); if (!t || w <= 0 || hh <= 0) return;
    int lw = (int)MAX(1u, t->d.width >> level), lh = (int)MAX(1u, t->d.height >> level);
    if (x + w > lw) w = lw - x; if (y + hh > lh) hh = lh - y;
    if (w <= 0 || hh <= 0) return;
    queue_upload(h, face, level, x, y, 0, w, hh, 1, data, pitch, 0);
}

// ---------------- frames, command buffers, the ring ----------------
typedef struct {
    VkCommandPool pool; VkCommandBuffer *cbs; int ncb, ucb;
    VkDescriptorPool *dpools; int ndp, udp;
    VkBuffer ring; Alloc ring_mem; uint32_t ring_pos;
    uint64_t last_seq;
    Garbage *garbage; int ngarb, cgarb;
} Frame;
static Frame frames[FRAMES]; static int fi;
static VkCommandBuffer cmd;   // being recorded (NULL: none)
typedef struct { uint64_t seq; VkFence fence; } Sub;
static Sub subs[64]; static int nsubs;
static VkFence free_fences[64]; static int nfree_fences;
static uint64_t committed_seq, completed_seq;
static pthread_mutex_t garb_mu = PTHREAD_MUTEX_INITIALIZER;
static VkBuffer zero_buf; static Alloc zero_mem;
static MtlTex dummy[3];   // 2D, cube, 3D: bound to unbound sampler slots

static void defer_free(int kind, uint64_t a, const Alloc *m) {
    pthread_mutex_lock(&garb_mu);
    Frame *f = &frames[fi];
    if (f->ngarb == f->cgarb) { f->cgarb = f->cgarb ? f->cgarb * 2 : 256; f->garbage = realloc(f->garbage, sizeof *f->garbage * (size_t)f->cgarb); }
    Garbage g = {kind, a, {0}}; if (m) g.mem = *m;
    f->garbage[f->ngarb++] = g;
    pthread_mutex_unlock(&garb_mu);
}
static void collect_garbage(Frame *f) {
    pthread_mutex_lock(&garb_mu);
    for (int i = 0; i < f->ngarb; i++) {
        Garbage *g = &f->garbage[i];
        if (g->kind == 0) { vkDestroyImage(dev, (VkImage)(uintptr_t)g->a, NULL); mem_free(&g->mem); }
        else if (g->kind == 1) vkDestroyImageView(dev, (VkImageView)(uintptr_t)g->a, NULL);
        else if (g->kind == 4) vkDestroyFramebuffer(dev, (VkFramebuffer)(uintptr_t)g->a, NULL);
        else if (g->kind == 5 && i + 1 < f->ngarb && f->garbage[i + 1].kind == 6) {   // a geometry cache range
            geo_free_now((int)(g->a >> 56), (uint32_t)((g->a >> 24) & 0xFFFFFFFFu), (uint32_t)f->garbage[i + 1].a); i++;
        }
        else if (g->kind == 3) { pthread_mutex_lock(&tex_mu); if (nfree_tex < 1024) free_tex[nfree_tex++] = (uint32_t)g->a; pthread_mutex_unlock(&tex_mu); }
        else { vkDestroyBuffer(dev, (VkBuffer)(uintptr_t)g->a, NULL); mem_free(&g->mem); }
    }
    f->ngarb = 0;
    pthread_mutex_unlock(&garb_mu);
}
static void poll_subs(void) {
    while (nsubs && vkGetFenceStatus(dev, subs[0].fence) == VK_SUCCESS) {
        __atomic_store_n(&completed_seq, subs[0].seq, __ATOMIC_RELEASE);
        vkResetFences(dev, 1, &subs[0].fence);
        free_fences[nfree_fences++] = subs[0].fence;
        memmove(subs, subs + 1, sizeof *subs * (size_t)--nsubs);
    }
}
static void wait_seq_gpu(uint64_t s) {
    poll_subs();
    if (completed_seq >= s || !nsubs) return;
    double t0 = now_ms();
    while (completed_seq < s && nsubs) {
        vkWaitForFences(dev, 1, &subs[0].fence, VK_TRUE, UINT64_MAX);
        poll_subs();
    }
    t_gpu_wait += now_ms() - t0;
}
static VkBuffer make_buffer(VkDeviceSize size, VkBufferUsageFlags use, VkMemoryPropertyFlags want, Alloc *a) {
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, use, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b; VKCHECK(vkCreateBuffer(dev, &ci, NULL, &b));
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(dev, b, &req);
    if (!mem_alloc(req, want, a)) rt_fatal("[vk] buffer of %llu bytes: out of memory", (unsigned long long)size);
    vkBindBufferMemory(dev, b, a->mem, a->off);
    return b;
}
static void frames_init(void) {
    for (int i = 0; i < FRAMES; i++) {
        Frame *f = &frames[i];
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, qfam};
        VKCHECK(vkCreateCommandPool(dev, &pci, NULL, &f->pool));
        f->ring = make_buffer(RING, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &f->ring_mem);
    }
    zero_buf = make_buffer(256, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &zero_mem);
    memset(zero_mem.map, 0, 256);
}
static VkCommandBuffer new_cmd(void) {
    Frame *f = &frames[fi];
    if (f->ucb == f->ncb) {
        f->cbs = realloc(f->cbs, sizeof *f->cbs * (size_t)(f->ncb + 1));
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, f->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VKCHECK(vkAllocateCommandBuffers(dev, &ai, &f->cbs[f->ncb++]));
    }
    VkCommandBuffer c = f->cbs[f->ucb++];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    VKCHECK(vkBeginCommandBuffer(c, &bi));
    return c;
}
// a clear of whole targets not yet applied: it becomes the load action of the next pass on them (on tile GPUs, a pass
// that loads its attachments costs a full read of them; one that clears them costs nothing)
static struct { int on, flags; MtlTarget color[4], depth; float rgba[4], z; uint8_t stencil; } pend;
static void flush_pending(void);
static void flush_uploads(void);
static void ensure_cmd(void) { if (!cmd) cmd = new_cmd(); }
static void end_pass(void);
static void submit(VkSemaphore wait, VkSemaphore signal) {
    if (!cmd) return;
    end_pass();
    VKCHECK(vkEndCommandBuffer(cmd));
    VkFence fence;
    poll_subs();
    if (nsubs == 64) { vkWaitForFences(dev, 1, &subs[0].fence, VK_TRUE, UINT64_MAX); poll_subs(); }
    if (nfree_fences) fence = free_fences[--nfree_fences];
    else { VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VKCHECK(vkCreateFence(dev, &fci, NULL, &fence)); }
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, wait ? 1u : 0u, &wait, &ws, 1, &cmd, signal ? 1u : 0u, &signal};
    VkResult r = vkQueueSubmit(queue, 1, &si, fence);
    if (r != VK_SUCCESS) rt_fatal("[vk] vkQueueSubmit: %d (device lost?)", (int)r);
    subs[nsubs++] = (Sub){++committed_seq, fence};
    frames[fi].last_seq = committed_seq;
    cmd = NULL;
}
static uint32_t ring_align;
static void st_consts_reset(void);
// bytes in this frame's ring: on overflow everything so far is submitted and waited for, and the ring starts over
static uint32_t ring_alloc(uint32_t n, uint8_t **p) {
    Frame *f = &frames[fi];
    uint32_t o = (f->ring_pos + ring_align - 1) & ~(ring_align - 1);
    if (n > RING) rt_fatal("[vk] %u bytes in one go: more than the ring", n);
    if (o + n > RING) {
        static int nlog; if (nlog++ < 5) rt_log("[vk] ring full (%u MiB in a frame): waiting for the GPU", RING >> 20);
        int had = cmd != NULL;
        submit(NULL, NULL);
        wait_seq_gpu(committed_seq);
        o = 0;
        st_consts_reset();
        if (had) ensure_cmd();
    }
    f->ring_pos = o + n;
    *p = (uint8_t *)f->ring_mem.map + o;
    return o;
}
// draws need about this much for constants and descriptors besides their vertex data
#define DRAW_EXTRA (64u << 10)
static int ring_reserve(uint64_t n) {
    n += DRAW_EXTRA;
    if (n > RING / 2) { static int nlog; if (nlog++ < 10) rt_log("[vk] a draw reading %llu bytes: skipped", (unsigned long long)n); return 0; }
    Frame *f = &frames[fi];
    if (f->ring_pos + ring_align + n > RING) { uint8_t *p; ring_alloc((uint32_t)n, &p); f->ring_pos -= (uint32_t)n; }   // forces the overflow now
    return 1;
}
static uint32_t ring_put(const void *src, uint32_t n) { uint8_t *p; uint32_t o = ring_alloc(n, &p); memcpy(p, src, n); return o; }

// image layout transitions (no render pass open): whole image, conservative scopes
static void transition(Tex *x, VkImageLayout to) {
    if (x->layout == to) return;
    ensure_cmd();
    VkImageAspectFlags asp = x->f.aspect == 1 ? VK_IMAGE_ASPECT_COLOR_BIT : x->f.aspect == 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        x->layout, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, x->img, {asp, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    x->layout = to;
}
static void flush_uploads(void) {
    if (!__atomic_load_n(&nups, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&up_mu);
    Upload *list = ups; int n = nups;
    ups = NULL; nups = cups = 0;
    pthread_mutex_unlock(&up_mu);
    for (int i = 0; i < n && pend.on; i++) {
        for (int j = 0; j < 4; j++) if (pend.color[j].tex == list[i].tex) flush_pending();
        if (pend.on && pend.depth.tex == list[i].tex) flush_pending();
    }
    end_pass();
    for (int i = 0; i < n; i++) {
        Upload *u = &list[i];
        pthread_mutex_lock(&tex_mu);
        Tex *x = tget(u->tex);
        pthread_mutex_unlock(&tex_mu);
        if (x) {
            VkBuffer src = frames[fi].ring; uint32_t o = 0;
            if (u->bytes > RING / 4) {   // big: a staging buffer of its own, freed with this frame
                Alloc m; src = make_buffer(u->bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &m);
                memcpy(m.map, u->data, u->bytes);
                defer_free(2, (uint64_t)(uintptr_t)src, &m);
            } else { uint8_t *p; o = ring_alloc((uint32_t)u->bytes, &p); memcpy(p, u->data, u->bytes); src = frames[fi].ring; }
            ensure_cmd();
            transition(x, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            uint32_t bl = x->f.block;
            VkBufferImageCopy c = {o, u->pitch / x->f.bytes * bl, (u->slice ? u->slice / u->pitch : (uint32_t)(u->h + bl - 1) / bl) * bl,
                {x->f.aspect == 1 ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT, (uint32_t)u->level, x->cube ? (uint32_t)u->face : 0, 1},
                {u->x, u->y, u->z}, {(uint32_t)u->w, (uint32_t)u->h, (uint32_t)u->d}};
            vkCmdCopyBufferToImage(cmd, src, x->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        }
        free(u->data);
    }
    free(list);
}

// ---------------- shaders ----------------
typedef struct { Sm3ShaderInfo info; VkShaderModule mod; uint32_t img_mask, smp_mask; } Shader;
#define NSH 16384
static Shader *shaders; static pthread_mutex_t sh_mu = PTHREAD_MUTEX_INITIALIZER;
static Shader *sh_find(uint32_t hash) {
    if (!shaders) return NULL;
    for (uint32_t i = hash & (NSH - 1), n = 0; n < NSH; i = (i + 1) & (NSH - 1), n++) {
        if (!shaders[i].mod) return NULL;
        if (shaders[i].info.hash == hash) return &shaders[i];
    }
    return NULL;
}
const Sm3ShaderInfo *mtlr_shader_info(uint32_t hash) { pthread_mutex_lock(&sh_mu); Shader *s = sh_find(hash); pthread_mutex_unlock(&sh_mu); return s ? &s->info : NULL; }
// images and samplers the module declares (bindings of set `stage`), and each image's dimension
static void scan_bindings(const uint32_t *w, uint32_t n, Shader *s) {
    uint32_t bound = w[3];
    uint32_t *binding = calloc(bound, 4), *type_of = calloc(bound, 4), *dim = calloc(bound, 4), *ptr_to = calloc(bound, 4);
    uint8_t *is_img = calloc(bound, 1), *is_smp = calloc(bound, 1);
    for (uint32_t i = 0; i < bound; i++) binding[i] = UINT32_MAX;
    for (uint32_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xFFFF, len = w[i] >> 16; if (!len) break;
        if (op == 71 && w[i + 2] == 33) binding[w[i + 1]] = w[i + 3];                     // Decorate Binding
        else if (op == 25) { is_img[w[i + 1]] = 1; dim[w[i + 1]] = w[i + 3]; }              // TypeImage
        else if (op == 26) is_smp[w[i + 1]] = 1;                                            // TypeSampler
        else if (op == 32) ptr_to[w[i + 1]] = w[i + 3];                                     // TypePointer
        else if (op == 59) type_of[w[i + 2]] = w[i + 1];                                    // Variable
        i += len;
    }
    for (uint32_t id = 0; id < bound; id++) {
        if (binding[id] == UINT32_MAX || !type_of[id]) continue;
        uint32_t t = ptr_to[type_of[id]], b = binding[id];
        if (is_img[t] && b < 16) {
            s->img_mask |= 1u << b;
            if (!s->info.sampler_type[b]) s->info.sampler_type[b] = dim[t] == 3 ? SM3_TEX_CUBE : dim[t] == 2 ? SM3_TEX_VOLUME : SM3_TEX_2D;
        } else if (is_smp[t] && b >= 16 && b < 32) s->smp_mask |= 1u << (b - 16);
    }
    free(binding); free(type_of); free(dim); free(ptr_to); free(is_img); free(is_smp);
}
uint32_t mtlr_shader_add(const uint32_t *tokens, uint32_t ntokens) {
    uint32_t hash = sm3_hash(tokens, ntokens);
    if (!active) return hash;
    pthread_mutex_lock(&sh_mu);
    if (!shaders) shaders = calloc(NSH, sizeof *shaders);
    Shader *have = sh_find(hash);
    pthread_mutex_unlock(&sh_mu);
    if (have) return hash;
    int vs = (tokens[0] >> 16) == 0xFFFE;
    char dir[1100], path[1200];
    snprintf(dir, sizeof dir, "%s/shader_cache_vk1", rt_data_dir); mkdir(dir, 0755);
    snprintf(path, sizeof path, "%s/%s_%08x.spv", dir, vs ? "vs" : "ps", hash);
    Shader s; memset(&s, 0, sizeof s);
    uint32_t *spv = NULL, nw = 0;
    FILE *f = fopen(path, "rb");
    if (f) {   // cached: Sm3ShaderInfo (function pointer not kept) then SPIR-V
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        if (sz > (long)sizeof s.info) {
            spv = malloc((size_t)sz);
            if (fread(&s.info, sizeof s.info, 1, f) == 1 && fread(spv, (size_t)sz - sizeof s.info, 1, f) == 1) nw = (uint32_t)((sz - (long)sizeof s.info) / 4);
            else { free(spv); spv = NULL; }
        }
        fclose(f);
    }
    if (!spv) {
        char err[256] = "";
        double t0 = now_ms();
        spv = sm3spv_convert(tokens, ntokens, &nw, &s.info, err, sizeof err);
        if (!spv) { rt_log("[vk] shader %s_%08x: %s", vs ? "vs" : "ps", hash, err); return hash; }
        static int nlog; if (nlog++ < 20 || now_ms() - t0 > 50) rt_log("[vk] converted %s_%08x (%.1f ms)", vs ? "vs" : "ps", hash, now_ms() - t0);
        f = fopen(path, "wb");
        if (f) { fwrite(&s.info, sizeof s.info, 1, f); fwrite(spv, 4, nw, f); fclose(f); }
    }
    s.info.function = "main";
    scan_bindings(spv, nw, &s);
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, (size_t)nw * 4, spv};
    VkResult r = vkCreateShaderModule(dev, &ci, NULL, &s.mod);
    free(spv);
    if (r != VK_SUCCESS) { rt_log("[vk] shader module %08x: %d", hash, (int)r); return hash; }
    pthread_mutex_lock(&sh_mu);
    if (!sh_find(hash)) {
        uint32_t i = hash & (NSH - 1);
        while (shaders[i].mod) i = (i + 1) & (NSH - 1);
        shaders[i] = s;
    } else vkDestroyShaderModule(dev, s.mod, NULL);
    pthread_mutex_unlock(&sh_mu);
    return hash;
}
void mtlr_load_shaders(const char *p, const Sm3ShaderInfo *t, int n) { (void)p; (void)t; (void)n; }
void mtlr_wait_shaders(void) {}
int mtlr_init_shaders_only(void) { return 0; }

// ---------------- state ----------------
typedef struct { uint32_t addr, stride, rate; } Stream;
typedef struct { MtlVertexElement e[32]; int n; } Layout;
static Layout layouts[NLAYOUT]; static int nlayouts = 1;
static struct {
    MtlTarget color[4], depth;
    float vp[6]; int sc[4];
    MtlBlend blend[4]; float blend_factor[4];
    MtlDepthStencil ds; MtlRaster rs;
    MtlTex tex[2][16]; MtlSampler samp[2][16];
    uint32_t vs, ps, layout;
    float consts[2][256 * 4]; int consts_dirty[2]; uint32_t consts_off[2];
    int iconsts[2][16][4]; uint32_t bconsts[2];
    int alpha_func, alpha_ref;
    Stream streams[16];
    uint32_t index_addr; int index_bytes;
} st;
static void st_consts_reset(void) { st.consts_off[0] = st.consts_off[1] = 0; }
static void flush_pending(void);
void mtlr_set_targets(const MtlTarget color[4], MtlTarget depth) {
    if (memcmp(st.color, color, sizeof st.color) || memcmp(&st.depth, &depth, sizeof depth)) flush_pending();
    memcpy(st.color, color, sizeof st.color); st.depth = depth;
}
void mtlr_set_viewport(float x, float y, float w, float h, float zmin, float zmax) { st.vp[0] = x; st.vp[1] = y; st.vp[2] = w; st.vp[3] = h; st.vp[4] = zmin; st.vp[5] = zmax; }
void mtlr_set_scissor(int x, int y, int w, int h) { st.sc[0] = x; st.sc[1] = y; st.sc[2] = w; st.sc[3] = h; }
void mtlr_set_blend(const MtlBlend rt[4], const float f[4]) { memcpy(st.blend, rt, sizeof st.blend); memcpy(st.blend_factor, f, sizeof st.blend_factor); }
void mtlr_set_depth_stencil(const MtlDepthStencil *d) { st.ds = *d; }
void mtlr_set_raster(const MtlRaster *r) { st.rs = *r; }
void mtlr_set_texture(int stage, int slot, MtlTex t, const MtlSampler *s) { st.tex[stage][slot] = t; if (s) st.samp[stage][slot] = *s; }
void mtlr_set_consts_i(int stage, int first, const int *v, int count) { if (first >= 0 && first + count <= 16) memcpy(st.iconsts[stage][first], v, sizeof(int) * 4 * (size_t)count); }
void mtlr_set_consts_b(int stage, uint32_t bits) { st.bconsts[stage] = bits; }
void mtlr_set_consts(int stage, int first, const float *v, int count) {
    if (first < 0 || first + count > 256) return;
    memcpy(&st.consts[stage][first * 4], v, sizeof(float) * 4 * (size_t)count); st.consts_dirty[stage] = 1;
}
void mtlr_set_alpha_test(int func, int ref) { st.alpha_func = func; st.alpha_ref = ref; }
void mtlr_set_stream(int i, uint32_t a, uint32_t stride, uint32_t rate) { if (i >= 0 && i < 16) st.streams[i] = (Stream){a, stride, rate}; }
void mtlr_set_indices(uint32_t a, int bytes) { st.index_addr = a; st.index_bytes = bytes; }
void mtlr_set_shaders(uint32_t vs, uint32_t ps, uint32_t layout) { st.vs = vs; st.ps = ps; st.layout = layout; }
uint32_t mtlr_vertex_layout(const MtlVertexElement *e, int n) {
    if (n > 32) n = 32;
    for (int i = 1; i < nlayouts; i++) if (layouts[i].n == n && !memcmp(layouts[i].e, e, sizeof *e * (size_t)n)) return (uint32_t)i;
    if (nlayouts >= NLAYOUT) rt_fatal("[vk] too many vertex layouts");
    layouts[nlayouts].n = n; memcpy(layouts[nlayouts].e, e, sizeof *e * (size_t)n);
    return (uint32_t)nlayouts++;
}

// vertex formats: the Vulkan format, its size, and the shader fixup (scale, BGRA) -- sm3spv.cpp
static VkFormat vfmt(uint8_t f, float *scale, int *bgra, uint32_t *size) {
    *scale = 1; *bgra = 0;
    switch (f) {
    case MTLR_VF_UCHAR4: *scale = 255; *size = 4; return VK_FORMAT_R8G8B8A8_UNORM;
    case MTLR_VF_UCHAR4N: *size = 4; return VK_FORMAT_R8G8B8A8_UNORM;
    case MTLR_VF_UCHAR4N_BGRA: *bgra = 1; *size = 4; return VK_FORMAT_R8G8B8A8_UNORM;
    case MTLR_VF_USHORT2: *scale = 65535; *size = 4; return VK_FORMAT_R16G16_UNORM;
    case MTLR_VF_USHORT4: *scale = 65535; *size = 8; return VK_FORMAT_R16G16B16A16_UNORM;
    case MTLR_VF_SHORT2: *scale = 32767; *size = 4; return VK_FORMAT_R16G16_SNORM;
    case MTLR_VF_SHORT4: *scale = 32767; *size = 8; return VK_FORMAT_R16G16B16A16_SNORM;
    case MTLR_VF_USHORT2N: *size = 4; return VK_FORMAT_R16G16_UNORM;
    case MTLR_VF_USHORT4N: *size = 8; return VK_FORMAT_R16G16B16A16_UNORM;
    case MTLR_VF_SHORT2N: *size = 4; return VK_FORMAT_R16G16_SNORM;
    case MTLR_VF_SHORT4N: *size = 8; return VK_FORMAT_R16G16B16A16_SNORM;
    case MTLR_VF_HALF2: *size = 4; return VK_FORMAT_R16G16_SFLOAT;
    case MTLR_VF_HALF4: *size = 8; return VK_FORMAT_R16G16B16A16_SFLOAT;
    case MTLR_VF_FLOAT: *size = 4; return VK_FORMAT_R32_SFLOAT;
    case MTLR_VF_FLOAT2: *size = 8; return VK_FORMAT_R32G32_SFLOAT;
    case MTLR_VF_FLOAT3: *size = 12; return VK_FORMAT_R32G32B32_SFLOAT;
    case MTLR_VF_INT1010102N: *size = 4; return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case MTLR_VF_UINT1010102N: *size = 4; return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default: *size = 16; return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}
static const MtlVertexElement *element_for(uint32_t layout, const Sm3Io *in) {
    for (int j = 0; j < layouts[layout].n; j++) {
        const MtlVertexElement *e = &layouts[layout].e[j];
        if (e->usage == in->usage && e->index == in->index) return e;
    }
    return NULL;
}

// ---------------- render passes ----------------
// one per attachment format set (load and store everything: D3D9 has no load actions; clears are draws-time clears),
// attachments kept in their attachment layouts (transitions happen outside passes)
// clear: the attachments a pass starts by clearing (bit i color i, 16 depth, 32 stencil: a pending full clear, see
// mtlr_clear); passes that differ only in that are compatible, so pipelines use the plain one
typedef struct { uint32_t color[4], depth, clear; VkRenderPass rp; } RpEnt;
static RpEnt rps[512]; static int nrps;
static VkRenderPass render_pass_ops(const uint32_t color[4], uint32_t depth, uint32_t clear) {
    for (int i = 0; i < nrps; i++) if (!memcmp(rps[i].color, color, sizeof rps[i].color) && rps[i].depth == depth && rps[i].clear == clear) return rps[i].rp;
    VkAttachmentDescription a[5]; VkAttachmentReference cr[4], dr; uint32_t na = 0, nc = 0;
    for (int i = 0; i < 4; i++) {
        if (!color[i]) { cr[i] = (VkAttachmentReference){VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED}; continue; }
        a[na] = (VkAttachmentDescription){0, (VkFormat)color[i], VK_SAMPLE_COUNT_1_BIT, (clear & (1u << i)) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        cr[i] = (VkAttachmentReference){na++, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        nc = (uint32_t)i + 1;
    }
    if (depth) {
        a[na] = (VkAttachmentDescription){0, (VkFormat)depth, VK_SAMPLE_COUNT_1_BIT, (clear & 16) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
            VK_ATTACHMENT_STORE_OP_STORE, (clear & 32) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        dr = (VkAttachmentReference){na++, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    }
    VkSubpassDescription sp = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, nc, cr, NULL, depth ? &dr : NULL, 0, NULL};
    VkRenderPassCreateInfo ci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, na, a, 1, &sp, 0, NULL};
    VkRenderPass rp = VK_NULL_HANDLE;
    VKCHECK(vkCreateRenderPass(dev, &ci, NULL, &rp));
    if (nrps < 512) { memcpy(rps[nrps].color, color, sizeof rps[nrps].color); rps[nrps].depth = depth; rps[nrps].clear = clear; rps[nrps++].rp = rp; }
    return rp;
}
static VkRenderPass render_pass(const uint32_t color[4], uint32_t depth) { return render_pass_ops(color, depth, 0); }
// framebuffers by attachment views; dropped when a texture they use goes (fb_forget)
typedef struct { VkRenderPass rp; VkImageView v[5]; uint32_t w, h; VkFramebuffer fb; } FbEnt;
static FbEnt *fbs; static int nfbs, cfbs;
static VkFramebuffer framebuffer(VkRenderPass rp, const VkImageView *v, int nv, uint32_t w, uint32_t h) {
    VkImageView key[5] = {0}; memcpy(key, v, sizeof *v * (size_t)nv);
    for (int i = 0; i < nfbs; i++) if (fbs[i].rp == rp && fbs[i].w == w && fbs[i].h == h && !memcmp(fbs[i].v, key, sizeof key)) return fbs[i].fb;
    VkFramebufferCreateInfo ci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, (uint32_t)nv, v, w, h, 1};
    VkFramebuffer fb; VKCHECK(vkCreateFramebuffer(dev, &ci, NULL, &fb));
    if (nfbs == cfbs) { cfbs = cfbs ? cfbs * 2 : 64; fbs = realloc(fbs, sizeof *fbs * (size_t)cfbs); }
    fbs[nfbs].rp = rp; memcpy(fbs[nfbs].v, key, sizeof key); fbs[nfbs].w = w; fbs[nfbs].h = h; fbs[nfbs++].fb = fb;
    return fb;
}
static void fb_forget(VkImageView v) {
    for (int i = 0; i < nfbs; i++) {
        int uses = 0; for (int j = 0; j < 5; j++) if (fbs[i].v[j] == v) uses = 1;
        if (uses) { defer_free(4, (uint64_t)(uintptr_t)fbs[i].fb, NULL); fbs[i--] = fbs[--nfbs]; }
    }
}

// ---------------- pipelines ----------------
typedef struct {
    uint32_t vs, ps, layout;
    uint32_t color[4], depth;      // VkFormat
    MtlBlend blend[4];
    uint16_t streams, inst;        // streams bound (bit per stream), per-instance streams
    uint8_t topo, lines, bias, pad;
} PsoKey;
typedef struct { uint64_t h; PsoKey k; VkPipeline p; } PsoEnt;
static PsoEnt *pso_tab; static uint32_t pso_cap, pso_n;
static uint64_t fnv(const void *p, size_t n) { const uint8_t *b = p; uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull; return h; }
static int pso_built; static double pso_ms;
static VkPipeline pipeline(const PsoKey *k) {
    uint64_t h = fnv(k, sizeof *k);
    if (pso_cap) for (uint32_t i = (uint32_t)h & (pso_cap - 1);; i = (i + 1) & (pso_cap - 1)) {
        if (!pso_tab[i].h) break;
        if (pso_tab[i].h == h && !memcmp(&pso_tab[i].k, k, sizeof *k)) return pso_tab[i].p;
    }
    Shader *vs = sh_find(k->vs), *ps = sh_find(k->ps);
    VkPipeline p = VK_NULL_HANDLE;
    if (vs && ps) {
        double t0 = now_ms();
        VkPipelineShaderStageCreateInfo stg[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs->mod, "main", NULL},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps->mod, "main", NULL}};
        VkVertexInputBindingDescription bind[17]; uint32_t nb = 0;
        VkVertexInputAttributeDescription attr[16]; uint32_t na = 0;
        int need_zero = 0;
        for (int i = 0; i < vs->info.ninputs; i++) {
            const Sm3Io *in = &vs->info.inputs[i];
            if (in->reg >= 16) continue;
            const MtlVertexElement *e = element_for(k->layout, in);
            float sc; int bg; uint32_t sz;
            if (e && e->stream < 15 && (k->streams & (1u << e->stream))) attr[na++] = (VkVertexInputAttributeDescription){in->reg, e->stream, vfmt(e->format, &sc, &bg, &sz), e->offset};
            else { attr[na++] = (VkVertexInputAttributeDescription){in->reg, 15, VK_FORMAT_R32G32B32A32_SFLOAT, 0}; need_zero = 1; }
        }
        for (uint32_t s = 0; s < 15; s++) if (k->streams & (1u << s))
            bind[nb++] = (VkVertexInputBindingDescription){s, 16, (k->inst & (1u << s)) ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (need_zero) bind[nb++] = (VkVertexInputBindingDescription){15, 0, VK_VERTEX_INPUT_RATE_VERTEX};
        VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, nb, bind, na, attr};
        static const VkPrimitiveTopology topo[3] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, topo[k->topo], VK_FALSE};
        VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_FALSE,
            k->lines ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_CLOCKWISE, k->bias, 0, 0, 0, 1};
        VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
        VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.maxDepthBounds = 1;
        static const VkBlendFactor BF[13] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
            VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
            VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_CONSTANT_COLOR,
            VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR};
#define BFX(v) ((v) < 13 ? BF[v] : VK_BLEND_FACTOR_ONE)
        VkPipelineColorBlendAttachmentState cb[4]; uint32_t ncol = 0;
        for (int i = 0; i < 4; i++) {
            if (k->color[i]) ncol = (uint32_t)i + 1;
            const MtlBlend *b = &k->blend[i];
            uint8_t m = b->mask;
            cb[i] = (VkPipelineColorBlendAttachmentState){b->enable, BFX(b->src), BFX(b->dst), (VkBlendOp)b->op, BFX(b->src_a), BFX(b->dst_a), (VkBlendOp)b->op_a,
                (VkColorComponentFlags)(((m >> 3) & 1) | ((m >> 1) & 2) | ((m << 1) & 4) | ((m << 3) & 8))};
            if (!k->color[i]) cb[i].colorWriteMask = 0;
        }
        VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_LOGIC_OP_COPY, ncol, cb, {0, 0, 0, 0}};
        static const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
            VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_DEPTH_BIAS,
            VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
        VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, sizeof dyn / sizeof *dyn, dyn};
        VkFormat df = (VkFormat)k->depth;
        int stencil = df == VK_FORMAT_D32_SFLOAT_S8_UINT || df == VK_FORMAT_D24_UNORM_S8_UINT;
        (void)stencil;
        VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, stg, &vi, &ia, NULL, &vp, &rs, &ms, &ds, &cbs, &dy,
            pipe_layout, render_pass(k->color, k->depth), 0, VK_NULL_HANDLE, -1};
        VkResult r = vkCreateGraphicsPipelines(dev, pcache, 1, &ci, NULL, &p);
        if (r != VK_SUCCESS) { p = VK_NULL_HANDLE; static int n; if (n++ < 20) rt_log("[vk] pipeline vs_%08x ps_%08x: %d", k->vs, k->ps, (int)r); }
        pso_built++; pso_ms += now_ms() - t0;
#undef BFX
    }
    if ((pso_n + 1) * 2 > pso_cap) {
        PsoEnt *o = pso_tab; uint32_t oc = pso_cap;
        pso_cap = oc ? oc * 2 : 1024; pso_tab = calloc(pso_cap, sizeof *pso_tab);
        for (uint32_t i = 0; i < oc; i++) if (o[i].h) { uint32_t j = (uint32_t)o[i].h & (pso_cap - 1); while (pso_tab[j].h) j = (j + 1) & (pso_cap - 1); pso_tab[j] = o[i]; }
        free(o);
    }
    uint32_t i = (uint32_t)h & (pso_cap - 1); while (pso_tab[i].h) i = (i + 1) & (pso_cap - 1);
    pso_tab[i] = (PsoEnt){h ? h : 1, *k, p}; pso_n++;
    return p;
}
static void save_pipeline_cache(void) {
    size_t sz = 0;
    if (!pcache || vkGetPipelineCacheData(dev, pcache, &sz, NULL) != VK_SUCCESS || !sz) return;
    void *d = malloc(sz);
    if (vkGetPipelineCacheData(dev, pcache, &sz, d) == VK_SUCCESS) {
        char p[1100], t[1110]; snprintf(p, sizeof p, "%s/pipelines_vk.bin", rt_data_dir); snprintf(t, sizeof t, "%s.tmp", p);
        FILE *f = fopen(t, "wb"); if (f) { fwrite(d, 1, sz, f); fclose(f); rename(t, p); }
    }
    free(d);
}

// samplers
typedef struct { MtlSampler k; VkSampler s; } SampEnt;
static SampEnt *samps; static int nsamps, csamps;
static VkSampler sampler(const MtlSampler *s) {
    MtlSampler k = *s; k.srgb = 0;
    for (int i = 0; i < nsamps; i++) if (!memcmp(&samps[i].k, &k, sizeof k)) return samps[i].s;
    static const VkSamplerAddressMode AM[6] = {VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
#define AMX(v) ((v) < 6 ? ((v) == 1 && !has_mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : AM[v]) : VK_SAMPLER_ADDRESS_MODE_REPEAT)
    int bc = k.border;
    if (k.u == 4 || k.v == 4 || k.w == 4) bc = 0;
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, NULL, 0, k.mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST, k.min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        k.mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST, AMX(k.u), AMX(k.v), AMX(k.w), k.lod_bias,
        has_aniso && k.aniso > 1, has_aniso && k.aniso > 1 ? MIN((float)k.aniso, props.limits.maxSamplerAnisotropy) : 1,
        k.dref != 0, VK_COMPARE_OP_LESS_OR_EQUAL, k.max_level, k.mip ? 1000.0f : k.max_level + 0.25f,
        bc == 2 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : bc == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_FALSE};
#undef AMX
    VkSampler v; VKCHECK(vkCreateSampler(dev, &ci, NULL, &v));
    if (nsamps == csamps) { csamps = csamps ? csamps * 2 : 64; samps = realloc(samps, sizeof *samps * (size_t)csamps); }
    samps[nsamps++] = (SampEnt){k, v};
    return v;
}

// ---------------- passes ----------------
static int pass_open; static MtlTarget pass_color[4], pass_depth; static uint32_t pass_w, pass_h;
static void begin_pass(void);
static void flush_pending(void) {   // apply it now (its targets are about to be read or replaced)
    if (!pend.on) return;
    MtlTarget c[4], d; memcpy(c, st.color, sizeof c); d = st.depth;
    memcpy(st.color, pend.color, sizeof st.color); st.depth = pend.depth;
    begin_pass(); end_pass();
    memcpy(st.color, c, sizeof c); st.depth = d;
}
static int dbg[8];   // draws, skipped (no pipeline), passes, clears, presents
static void target_size(uint32_t *w, uint32_t *h) {
    Tex *t = tget(st.color[0].tex); int lv = st.color[0].level;
    if (!t) { t = tget(st.depth.tex); lv = st.depth.level; }
    *w = t ? MAX(1u, t->d.width >> lv) : 1; *h = t ? MAX(1u, t->d.height >> lv) : 1;
}
static void end_pass(void) { if (pass_open) { vkCmdEndRenderPass(cmd); pass_open = 0; } }
static int depth_has_stencil(Tex *d) { return d && d->f.aspect == 6; }
static void begin_pass(void) {
    end_pass();
    ensure_cmd();
    uint32_t fmt[4] = {0}, dfmt = 0; VkImageView views[5]; int nv = 0;
    uint32_t w = UINT32_MAX, h = UINT32_MAX;
    for (int i = 0; i < 4; i++) {
        Tex *x = tget(st.color[i].tex);
        if (!x) continue;
        transition(x, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        fmt[i] = (uint32_t)(st.color[i].srgb && x->f.srgb ? x->f.srgb : x->f.vk);
        views[nv++] = target_view(x, &st.color[i]);
        w = MIN(w, MAX(1u, x->d.width >> st.color[i].level)); h = MIN(h, MAX(1u, x->d.height >> st.color[i].level));
    }
    Tex *d = tget(st.depth.tex);
    if (d) {
        transition(d, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        dfmt = (uint32_t)d->f.vk;
        views[nv++] = target_view(d, &st.depth);
        w = MIN(w, MAX(1u, d->d.width >> st.depth.level)); h = MIN(h, MAX(1u, d->d.height >> st.depth.level));
    }
    if (w == UINT32_MAX) { w = h = 1; }
    uint32_t clear = 0; VkClearValue cv[5]; int ncv = 0;
    if (pend.on && !memcmp(pend.color, st.color, sizeof pend.color) && !memcmp(&pend.depth, &st.depth, sizeof pend.depth)) {
        for (int i = 0; i < 4; i++) if (fmt[i]) {
            if (pend.flags & MTLR_CLEAR_COLOR) { clear |= 1u << i; memcpy(cv[ncv].color.float32, pend.rgba, sizeof pend.rgba); }
            ncv++;
        }
        if (dfmt) {
            if (pend.flags & MTLR_CLEAR_DEPTH) clear |= 16;
            if ((pend.flags & MTLR_CLEAR_STENCIL) && depth_has_stencil(d)) clear |= 32;
            cv[ncv].depthStencil.depth = pend.z; cv[ncv].depthStencil.stencil = pend.stencil; ncv++;
        }
        pend.on = 0;
    }
    VkRenderPass rp = render_pass(fmt, dfmt), rpo = clear ? render_pass_ops(fmt, dfmt, clear) : rp;
    VkRenderPassBeginInfo bi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rpo, framebuffer(rp, views, nv, w, h), {{0, 0}, {w, h}},
                                clear ? (uint32_t)ncv : 0, clear ? cv : NULL};
    vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    pass_open = 1; memcpy(pass_color, st.color, sizeof pass_color); pass_depth = st.depth; pass_w = w; pass_h = h;
    dbg[2]++;
}
static int same_targets(void) { return pass_open && !memcmp(pass_color, st.color, sizeof pass_color) && !memcmp(&pass_depth, &st.depth, sizeof pass_depth); }
// textures a draw samples must be readable before the pass starts: if one is still being written (target, upload)
// the pass is split around its transition
static int is_target_now(MtlTex t) {
    if (!t) return 0;
    for (int i = 0; i < 4; i++) if (st.color[i].tex == t) return 1;
    return st.depth.tex == t;
}

// ---------------- draws ----------------
typedef struct { float scale[16]; uint32_t bgra; } AttrFix;
static int prof = -1;
#define PROF(i) do { if (prof) { double t_ = now_ms(); t_sect[i] += t_ - t_last; t_last = t_; } } while (0)
static int prepare_draw(int prim) {
    if (prof < 0) prof = getenv("RT_VK_PROFILE") != NULL;
    double t_last = prof ? now_ms() : 0;
    if (!active || !frames[0].pool) return 0;
    pthread_mutex_lock(&sh_mu); Shader *vs = sh_find(st.vs), *ps = sh_find(st.ps); pthread_mutex_unlock(&sh_mu);
    if (!vs || !ps) { dbg[1]++; return 0; }
    flush_uploads();
    // sampled textures to the shader-read layout (outside a pass)
    for (int sg = 0; sg < 2; sg++) {
        Shader *s = sg ? ps : vs;
        for (int t = 0; t < 16; t++) {
            if (!(s->img_mask & (1u << t))) continue;
            Tex *x = tget(st.tex[sg][t]);
            if (x && x->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && !is_target_now(st.tex[sg][t])) {
                if (pass_open) end_pass();
                transition(x, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        }
    }
    if (!same_targets()) begin_pass();
    PsoKey k; memset(&k, 0, sizeof k);
    k.vs = st.vs; k.ps = st.ps; k.layout = st.layout;
    for (int i = 0; i < 4; i++) {
        Tex *x = tget(st.color[i].tex);
        if (x) { k.color[i] = (uint32_t)(st.color[i].srgb && x->f.srgb ? x->f.srgb : x->f.vk); k.blend[i] = st.blend[i]; }
    }
    Tex *dt = tget(st.depth.tex);
    if (dt) k.depth = (uint32_t)dt->f.vk;
    for (int j = 0; j < layouts[st.layout].n; j++) {
        int s = layouts[st.layout].e[j].stream;
        if (s < 15 && st.streams[s].addr && st.streams[s].stride) { k.streams |= (uint16_t)(1u << s); if (st.streams[s].rate) k.inst |= (uint16_t)(1u << s); }
    }
    k.topo = prim == 0 ? 0 : prim <= 2 ? 1 : 2;
    k.lines = st.rs.fill == 1 && has_fill_lines;
    k.bias = st.rs.depth_bias != 0 || st.rs.slope_bias != 0;
    PROF(0);
    VkPipeline p = pipeline(&k);
    PROF(1);
    if (!p) { dbg[1]++; return 0; }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    // dynamic state
    {
        uint32_t tw = pass_w, th = pass_h;
        float vx = st.vp[0] + 0.5f, vy = st.vp[1] + 0.5f, vw = st.vp[2], vh = st.vp[3];   // D3D9 pixel centers: half a pixel
        if (vw <= 0) vw = 1; if (vh <= 0) vh = 1;
        VkViewport v = {vx, vy + vh, vw, -vh, st.vp[4], st.vp[5]};
        vkCmdSetViewport(cmd, 0, 1, &v);
        int sx = MAX(0, st.sc[0]), sy = MAX(0, st.sc[1]), sw = st.sc[2], sh = st.sc[3];
        if (sx >= (int)tw || sy >= (int)th || sw <= 0 || sh <= 0) { sx = sy = 0; sw = sh = 0; }
        else { sw = MIN(sw, (int)tw - sx); sh = MIN(sh, (int)th - sy); }
        VkRect2D sc = {{sx, sy}, {(uint32_t)sw, (uint32_t)sh}};
        vkCmdSetScissor(cmd, 0, 1, &sc);
        vkCmdSetBlendConstants(cmd, st.blend_factor);
        int has_st = depth_has_stencil(dt) && st.ds.stencil;
        vkCmdSetDepthTestEnable(cmd, dt && st.ds.depth_test);
        vkCmdSetDepthWriteEnable(cmd, dt && st.ds.depth_write);
        vkCmdSetDepthCompareOp(cmd, (VkCompareOp)st.ds.depth_func);
        vkCmdSetStencilTestEnable(cmd, has_st);
        vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT, (VkStencilOp)st.ds.front.fail, (VkStencilOp)st.ds.front.pass, (VkStencilOp)st.ds.front.zfail, (VkCompareOp)st.ds.front.func);
        vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT, (VkStencilOp)st.ds.back.fail, (VkStencilOp)st.ds.back.pass, (VkStencilOp)st.ds.back.zfail, (VkCompareOp)st.ds.back.func);
        vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, st.ds.read_mask);
        vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, st.ds.write_mask);
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, st.ds.ref);
        if (k.bias) vkCmdSetDepthBias(cmd, st.rs.depth_bias, 0, st.rs.slope_bias);
        vkCmdSetCullMode(cmd, st.rs.cull == 1 ? VK_CULL_MODE_FRONT_BIT : st.rs.cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE);
        vkCmdSetFrontFace(cmd, st.rs.ccw_front ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
        static const VkPrimitiveTopology PT[5] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
            VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
        vkCmdSetPrimitiveTopology(cmd, PT[prim >= 0 && prim < 5 ? prim : 3]);
    }
    {   // vertex input fixups (sm3spv.cpp)
        AttrFix fx; for (int i = 0; i < 16; i++) fx.scale[i] = 1; fx.bgra = 0;
        for (int i = 0; i < vs->info.ninputs; i++) {
            const Sm3Io *in = &vs->info.inputs[i];
            const MtlVertexElement *e = element_for(st.layout, in);
            if (!e || in->reg >= 16) continue;
            int bg; uint32_t sz; vfmt(e->format, &fx.scale[in->reg], &bg, &sz);
            if (bg) fx.bgra |= 1u << in->reg;
        }
        vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof fx, &fx);
    }
    PROF(2);
    // descriptors
    {
        Frame *f = &frames[fi];
        VkDescriptorSet sets[2];
        for (;;) {
            if (f->udp < f->ndp) {
                VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, f->dpools[f->udp], 2, set_layout};
                if (vkAllocateDescriptorSets(dev, &ai, sets) == VK_SUCCESS) break;
                f->udp++; continue;
            }
            VkDescriptorPoolSize ps_[3] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16384}, {VK_DESCRIPTOR_TYPE_SAMPLER, 16384}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16384}};
            VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 4096, 3, ps_};
            f->dpools = realloc(f->dpools, sizeof *f->dpools * (size_t)(f->ndp + 1));
            VKCHECK(vkCreateDescriptorPool(dev, &pci, NULL, &f->dpools[f->ndp++]));
        }
        VkWriteDescriptorSet w[2 * (32 + SM3_CBV_COUNT)]; int nw = 0;
        VkDescriptorImageInfo ii[2][32]; VkDescriptorBufferInfo bi[2][SM3_CBV_COUNT];
        for (int sg = 0; sg < 2; sg++) {
            Shader *s = sg ? ps : vs;
            Sm3SamplerState ss[16]; memset(ss, 0, sizeof ss);
            for (int t = 0; t < 16; t++) {
                int ty = s->info.sampler_type[t];
                if (!(s->img_mask & (1u << t)) && !(s->smp_mask & (1u << t))) continue;
                Tex *x = tget(st.tex[sg][t]);
                int want3d = ty == SM3_TEX_VOLUME, wantcube = ty == SM3_TEX_CUBE;
                if (x && ((x->d.type == MTLR_TEX_3D) != want3d || (x->cube != 0) != wantcube)) x = NULL;   // wrong kind for the shader
                if (x && is_target_now(st.tex[sg][t])) x = NULL;   // feedback loop: not allowed in Vulkan
                if (!x) ss[t].is_null = 1;
                else { ss[t].texture_type = (uint32_t)ty; ss[t].use_dref = st.samp[sg][t].dref; ss[t].dref_clamp = 1; ss[t].dref_scale = 1; }
                Tex *bound = x ? x : tget(dummy[want3d ? 2 : wantcube ? 1 : 0]);
                if (s->img_mask & (1u << t)) {
                    ii[sg][t] = (VkDescriptorImageInfo){VK_NULL_HANDLE, x ? sample_view(x, st.samp[sg][t].srgb) : bound->sample, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    w[nw++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[sg], (uint32_t)t, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii[sg][t], NULL, NULL};
                }
                if (s->smp_mask & (1u << t)) {
                    MtlSampler def = {1, 1, 0, 1, 2, 2, 2, 0, 0, 0, 0, 0};
                    ii[sg][16 + t] = (VkDescriptorImageInfo){sampler(x ? &st.samp[sg][t] : &def), VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
                    w[nw++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[sg], 16u + (uint32_t)t, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &ii[sg][16 + t], NULL, NULL};
                }
            }
            for (int c = 0; c < SM3_CBV_COUNT; c++) {
                if (!(s->info.cbv_mask & (1u << c))) continue;
                uint32_t off = 0, size = 0;
                if (c == SM3_CBV_FLOAT) {
                    size = sg ? 224 * 16 : 256 * 16;
                    if (st.consts_dirty[sg] || !st.consts_off[sg]) { st.consts_off[sg] = ring_put(st.consts[sg], size) + 1; st.consts_dirty[sg] = 0; }
                    off = st.consts_off[sg] - 1;
                } else if (c == SM3_CBV_INT) { size = sizeof st.iconsts[sg]; off = ring_put(st.iconsts[sg], size); }
                else if (c == SM3_CBV_BOOL) { uint32_t b[16]; for (int i = 0; i < 16; i++) b[i] = (st.bconsts[sg] >> i) & 1; size = sizeof b; off = ring_put(b, size); }
                else if (c == SM3_CBV_ALPHA_TEST) { Sm3AlphaTest a = {(uint32_t)st.alpha_func, 0, (uint32_t)st.alpha_ref}; size = sizeof a; off = ring_put(&a, size); }
                else if (c == SM3_CBV_POINT_ARGS) { Sm3PointArgs pa = {0, 1, 1, 64}; size = sizeof pa; off = ring_put(&pa, size); }
                else if (c == SM3_CBV_SAMPLER_STATE) { size = sizeof ss; off = ring_put(ss, size); }
                else { uint8_t z[256] = {0}; size = 256; off = ring_put(z, size); }   // clip planes (none), fog, texture stages: zeros
                bi[sg][c] = (VkDescriptorBufferInfo){f->ring, off, size};
                w[nw++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[sg], 32u + (uint32_t)c, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &bi[sg][c], NULL};
            }
        }
        vkUpdateDescriptorSets(dev, (uint32_t)nw, w, 0, NULL);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 2, sets, 0, NULL);
    }
    PROF(3);
    dbg[0]++;
    return 1;
}
// ---------------- the geometry cache ----------------
// Copying every draw's vertices and indices into the ring costs more CPU than anything else here (a mesh's submeshes
// each read much of its vertex buffer). Data that hasn't been written for a while (static meshes) is kept in GPU-visible
// arenas instead, keyed by guest range; the D3D9 layer reports writes (mtlr_guest_written: buffer locks, its UP-draw
// ring), page by page, and a range written since its copy was made is copied again. Ranges written in the last frame or
// two (dynamic buffers) keep going through the ring. RT_VK_NO_GEO_CACHE=1 turns it off.
uint32_t *vkr_page_frame;   // frame number of the last write to each 16 KiB guest page (0: never)
static uint32_t frame_no = 2;
void mtlr_guest_written(uint32_t addr, uint32_t n) {
    if (!vkr_page_frame || !n) return;
    uint32_t p0 = addr >> GPAGE_SHIFT, p1 = (uint32_t)(((uint64_t)addr + n - 1) >> GPAGE_SHIFT);
    for (uint32_t p = p0; p <= p1; p++) vkr_page_frame[p] = frame_no;
}
static uint32_t last_write(uint32_t addr, uint32_t n) {
    uint32_t m = 0, p0 = addr >> GPAGE_SHIFT, p1 = (uint32_t)(((uint64_t)addr + n - 1) >> GPAGE_SHIFT);
    for (uint32_t p = p0; p <= p1; p++) if (vkr_page_frame[p] > m) m = vkr_page_frame[p];
    return m;
}
#define ARENA (32u << 20)
#define NARENA 12
typedef struct { VkBuffer buf; Alloc mem; Range *free; } Arena;
static Arena arenas[NARENA]; static int narenas;
typedef struct { uint32_t addr, bytes, frame, used; int arena; uint32_t off; uint32_t lo, hi; } GeoEnt;   // lo/hi: index ranges
static GeoEnt *geo; static uint32_t geo_cap, geo_n;
static int geo_on = -1;
static int range_take(Range **fl, uint32_t n, uint32_t *off) {
    for (Range **pr = fl; *pr; pr = &(*pr)->next) {
        Range *r = *pr; VkDeviceSize o = (r->off + 15) & ~15ull;
        if (o + n > r->off + r->size) continue;
        VkDeviceSize end = r->off + r->size;
        if (o > r->off) { r->size = o - r->off; if (end > o + n) { Range *x = malloc(sizeof *x); x->off = o + n; x->size = end - x->off; x->next = r->next; r->next = x; } }
        else if (end > o + n) { r->off = o + n; r->size = end - r->off; }
        else { *pr = r->next; free(r); }
        *off = (uint32_t)o; return 1;
    }
    return 0;
}
static void range_give(Range **fl, uint32_t off, uint32_t n) {
    Range **pr = fl;
    while (*pr && (*pr)->off < off) pr = &(*pr)->next;
    Range *x = malloc(sizeof *x); x->off = off; x->size = n; x->next = *pr; *pr = x;
    if (x->next && x->off + x->size == x->next->off) { Range *y = x->next; x->size += y->size; x->next = y->next; free(y); }
    for (Range *q = *fl; q && q != x; q = q->next) if (q->next == x && q->off + q->size == x->off) { q->size += x->size; q->next = x->next; free(x); break; }
}
static void geo_release(GeoEnt *e) { defer_free(5, ((uint64_t)e->arena << 56) | ((uint64_t)e->off << 24) | 0, NULL); defer_free(6, e->bytes, NULL); }
static void geo_free_now(int arena, uint32_t off, uint32_t bytes) { range_give(&arenas[arena].free, off, (bytes + 15) & ~15u); }
static GeoEnt *geo_find(uint32_t addr, uint32_t bytes, uint32_t *slot) {
    uint32_t h = (addr * 2654435761u) ^ (bytes * 40503u);
    for (uint32_t i = h & (geo_cap - 1);; i = (i + 1) & (geo_cap - 1)) {
        if (!geo[i].bytes) { *slot = i; return NULL; }
        if (geo[i].addr == addr && geo[i].bytes == bytes) { *slot = i; return &geo[i]; }
    }
}
static void geo_remove(uint32_t i) {   // open addressing: re-insert the run after it
    geo[i].bytes = 0; geo_n--;
    for (uint32_t j = (i + 1) & (geo_cap - 1); geo[j].bytes; j = (j + 1) & (geo_cap - 1)) {
        GeoEnt e = geo[j]; geo[j].bytes = 0; geo_n--;
        uint32_t s; geo_find(e.addr, e.bytes, &s); geo[s] = e; geo_n++;
    }
}
static void geo_evict_old(void) {   // ranges not drawn for a while make room
    for (uint32_t i = 0; i < geo_cap;) {
        if (geo[i].bytes && geo[i].used + 30 < frame_no) { geo_release(&geo[i]); geo_remove(i); }   // (re-check slot i: the run moved up)
        else i++;
    }
}
static int arena_alloc(uint32_t n, int *arena, uint32_t *off) {
    for (int pass = 0; pass < 3; pass++) {
        for (int a = 0; a < narenas; a++) if (range_take(&arenas[a].free, n, off)) { *arena = a; return 1; }
        if (pass == 0 && narenas < NARENA) {
            Arena *A = &arenas[narenas];
            A->buf = make_buffer(ARENA, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &A->mem);
            A->free = calloc(1, sizeof *A->free); A->free->size = ARENA;
            narenas++;
        } else if (pass == 1) geo_evict_old();
    }
    return 0;
}
// the GPU copy of guest range [addr, addr + bytes): its buffer and offset; 0 when it should go through the ring
static int geo_get(uint32_t addr, uint32_t bytes, int index_bytes, VkBuffer *buf, uint32_t *off, uint32_t *lo, uint32_t *hi) {
    if (geo_on < 0) geo_on = !getenv("RT_VK_NO_GEO_CACHE");
    if (!geo_on || !vkr_page_frame || bytes > ARENA / 4) return 0;
    if (!geo) { geo_cap = 8192; geo = calloc(geo_cap, sizeof *geo); }
    uint32_t lw = last_write(addr, bytes), slot;
    GeoEnt *e = geo_find(addr, bytes, &slot);
    if (e && lw >= e->frame) { geo_release(e); geo_remove(slot); e = NULL; geo_find(addr, bytes, &slot); }
    if (!e) {
        if (lw + 2 > frame_no) return 0;   // written lately: dynamic
        int a; uint32_t o;
        if (!arena_alloc((bytes + 15) & ~15u, &a, &o)) return 0;
        if ((geo_n + 1) * 2 > geo_cap) {   // grow (rehash)
            GeoEnt *old = geo; uint32_t oc = geo_cap;
            geo_cap *= 2; geo = calloc(geo_cap, sizeof *geo); geo_n = 0;
            for (uint32_t i = 0; i < oc; i++) if (old[i].bytes) { uint32_t s2; geo_find(old[i].addr, old[i].bytes, &s2); geo[s2] = old[i]; geo_n++; }
            free(old); geo_find(addr, bytes, &slot);
        }
        e = &geo[slot];
        *e = (GeoEnt){addr, bytes, frame_no, frame_no, a, o, 0, 0};
        memcpy((uint8_t *)arenas[a].mem.map + o, guest + addr, bytes);
        if (index_bytes) {
            uint32_t l = UINT32_MAX, h = 0, n = bytes / (uint32_t)index_bytes;
            if (index_bytes == 4) { const uint32_t *x = (const uint32_t *)(guest + addr); for (uint32_t i = 0; i < n; i++) { l = MIN(l, x[i]); h = MAX(h, x[i]); } }
            else { const uint16_t *x = (const uint16_t *)(guest + addr); for (uint32_t i = 0; i < n; i++) { l = MIN(l, x[i]); h = MAX(h, x[i]); } }
            e->lo = l; e->hi = h;
        }
        geo_n++;
    }
    e->used = frame_no;
    *buf = arenas[e->arena].buf; *off = e->off;
    if (lo) { *lo = e->lo; *hi = e->hi; }
    return 1;
}

// bytes of stream data a draw reads: vertices [lo, hi] of per-vertex streams, `inst` elements of per-instance ones
static uint64_t stream_bytes(int s, uint32_t lo, uint32_t hi, uint32_t inst, uint32_t *base) {
    Stream *sm = &st.streams[s];
    int used = 0; uint32_t end = 0;
    for (int j = 0; j < layouts[st.layout].n; j++) {
        const MtlVertexElement *e = &layouts[st.layout].e[j];
        if (e->stream != s) continue;
        float sc; int bg; uint32_t sz; vfmt(e->format, &sc, &bg, &sz);
        used = 1; end = MAX(end, (uint32_t)e->offset + sz);
    }
    if (!used || !sm->addr || !sm->stride) return 0;
    uint32_t n = sm->rate ? (inst + sm->rate - 1) / sm->rate : hi - lo + 1;
    *base = sm->rate ? 0 : lo;
    return (uint64_t)(n ? n - 1 : 0) * sm->stride + end;
}
static uint64_t draw_bytes(uint32_t lo, uint32_t hi, uint32_t inst) {
    uint64_t t = 0; uint32_t b;
    for (int s = 0; s < 15; s++) t += (stream_bytes(s, lo, hi, inst, &b) + 63) & ~63ull;
    return t;
}
// copied into the ring and bound so that vertex lo is at offset 0
static void bind_streams(uint32_t lo, uint32_t hi, uint32_t inst) {
    VkBuffer bufs[16]; VkDeviceSize offs[16], strides[16];
    for (int s = 0; s < 16; s++) { bufs[s] = zero_buf; offs[s] = 0; strides[s] = s == 15 ? 0 : 16; }
    for (int s = 0; s < 15; s++) {
        uint32_t base = 0;
        uint64_t bytes = stream_bytes(s, lo, hi, inst, &base);
        if (!bytes) continue;
        uint32_t src = st.streams[s].addr + base * st.streams[s].stride, o;
        if (geo_get(src, (uint32_t)bytes, 0, &bufs[s], &o, NULL, NULL)) offs[s] = o;
        else { bufs[s] = frames[fi].ring; offs[s] = ring_put(guest + src, (uint32_t)bytes); }
        strides[s] = st.streams[s].stride;
    }
    vkCmdBindVertexBuffers2(cmd, 0, 16, bufs, offs, NULL, strides);
}
// room in the ring for a whole draw, made before anything of it is recorded (an overflow submits the command buffer)
static int ring_reserve(uint64_t n);
static void draw_(int prim, uint32_t first, uint32_t count, uint32_t inst);
void mtlr_draw(int prim, uint32_t first, uint32_t count, uint32_t inst) { double t0 = now_ms(); draw_(prim, first, count, inst); t_draw += now_ms() - t0; }
static void draw_(int prim, uint32_t first, uint32_t count, uint32_t inst) {
    if (!count || !guest || !active || !frames[0].pool) return;
    if (!ring_reserve(draw_bytes(first, first + count - 1, inst ? inst : 1)) || !prepare_draw(prim)) return;
    bind_streams(first, first + count - 1, inst ? inst : 1);
    vkCmdDraw(cmd, count, inst ? inst : 1, 0, 0);
}
static void draw_indexed_(int prim, uint32_t first, uint32_t count, int32_t base, uint32_t inst);
void mtlr_draw_indexed(int prim, uint32_t first, uint32_t count, int32_t base, uint32_t inst) {
    double t0 = now_ms(); draw_indexed_(prim, first, count, base, inst); t_draw += now_ms() - t0;
}
static void draw_indexed_(int prim, uint32_t first, uint32_t count, int32_t base, uint32_t inst) {
    if (!count || !st.index_addr || !guest || !active || !frames[0].pool) return;
    uint32_t ia = st.index_addr + first * (uint32_t)st.index_bytes, ibytes = count * (uint32_t)st.index_bytes;
    const uint8_t *ip = guest + ia;
    uint32_t lo = UINT32_MAX, hi = 0, ioff = 0;
    VkBuffer ibuf = VK_NULL_HANDLE;
    if (!geo_get(ia, ibytes, st.index_bytes, &ibuf, &ioff, &lo, &hi)) {
        ibuf = VK_NULL_HANDLE;
        if (st.index_bytes == 4) { const uint32_t *x = (const uint32_t *)ip; for (uint32_t i = 0; i < count; i++) { lo = MIN(lo, x[i]); hi = MAX(hi, x[i]); } }
        else { const uint16_t *x = (const uint16_t *)ip; for (uint32_t i = 0; i < count; i++) { lo = MIN(lo, x[i]); hi = MAX(hi, x[i]); } }
    }
    int64_t vlo = (int64_t)lo + base, vhi = (int64_t)hi + base;
    if (vlo < 0) { static int n; if (n++ < 5) rt_log("[vk] indexed draw below vertex 0"); return; }
    if (!ring_reserve(draw_bytes((uint32_t)vlo, (uint32_t)vhi, inst ? inst : 1) + count * 4u) || !prepare_draw(prim)) return;
    if (!ibuf) { ibuf = frames[fi].ring; ioff = ring_put(ip, ibytes); }
    bind_streams((uint32_t)vlo, (uint32_t)vhi, inst ? inst : 1);
    vkCmdBindIndexBuffer(cmd, ibuf, ioff, st.index_bytes == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
    vkCmdDrawIndexed(cmd, count, inst ? inst : 1, 0, (int32_t)(base - (int64_t)vlo), 0);
}

void mtlr_clear(int flags, const float color[4], float depth, uint8_t stencil) {
    if (!active || !frames[0].pool) return;
    flush_uploads();
    if (!same_targets()) {
        uint32_t tw, th; target_size(&tw, &th);
        int full = st.vp[0] <= 0 && st.vp[1] <= 0 && st.vp[0] + st.vp[2] >= (float)tw && st.vp[1] + st.vp[3] >= (float)th;
        if (full && !getenv("RT_VK_NO_CLEAR_OPS")) {
            if (pend.on && (memcmp(pend.color, st.color, sizeof pend.color) || memcmp(&pend.depth, &st.depth, sizeof pend.depth))) flush_pending();
            if (!pend.on) { pend.flags = 0; memcpy(pend.color, st.color, sizeof pend.color); pend.depth = st.depth; }
            pend.on = 1; pend.flags |= flags;
            if (flags & MTLR_CLEAR_COLOR) memcpy(pend.rgba, color, sizeof pend.rgba);
            if (flags & MTLR_CLEAR_DEPTH) pend.z = depth;
            if (flags & MTLR_CLEAR_STENCIL) pend.stencil = stencil;
            dbg[3]++;
            return;
        }
        begin_pass();
    }
    VkClearAttachment a[5]; uint32_t n = 0;
    if (flags & MTLR_CLEAR_COLOR)
        for (int i = 0; i < 4; i++) if (tget(st.color[i].tex)) {
            a[n] = (VkClearAttachment){VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)i, {{{0}}}};
            memcpy(a[n].clearValue.color.float32, color, sizeof(float) * 4); n++;
        }
    Tex *d = tget(st.depth.tex);
    if (d && (flags & (MTLR_CLEAR_DEPTH | MTLR_CLEAR_STENCIL))) {
        VkImageAspectFlags asp = 0;
        if (flags & MTLR_CLEAR_DEPTH) asp |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if ((flags & MTLR_CLEAR_STENCIL) && depth_has_stencil(d)) asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (asp) { a[n] = (VkClearAttachment){asp, 0, {{{0}}}}; a[n].clearValue.depthStencil.depth = depth; a[n].clearValue.depthStencil.stencil = stencil; n++; }
    }
    if (!n) return;
    int x0 = MAX(0, (int)st.vp[0]), y0 = MAX(0, (int)st.vp[1]);
    int x1 = MIN((int)pass_w, (int)(st.vp[0] + st.vp[2])), y1 = MIN((int)pass_h, (int)(st.vp[1] + st.vp[3]));
    if (x1 <= x0 || y1 <= y0) return;
    VkClearRect r = {{{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, 0, 1};
    vkCmdClearAttachments(cmd, n, a, 1, &r);
    dbg[3]++;
}

void mtlr_copy(MtlTex s, const int sr[4], MtlTex d, const int dr[4], int linear) {
    Tex *a = tget(s), *b = tget(d);
    if (!active || !a || !b || !frames[0].pool) return;
    flush_uploads(); flush_pending(); end_pass(); ensure_cmd();
    transition(a, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(b, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageAspectFlags asp = a->f.aspect == 1 ? VK_IMAGE_ASPECT_COLOR_BIT : a->f.aspect == 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    int sw = sr[2] - sr[0], sh = sr[3] - sr[1], dw = dr[2] - dr[0], dh = dr[3] - dr[1];
    if (sw == dw && sh == dh && a->f.vk == b->f.vk) {
        VkImageCopy c = {{asp, 0, 0, 1}, {sr[0], sr[1], 0}, {asp, 0, 0, 1}, {dr[0], dr[1], 0}, {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdCopyImage(cmd, a->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    } else {
        if (a->f.aspect != b->f.aspect) return;
        VkImageBlit bl = {{asp, 0, 0, 1}, {{sr[0], sr[1], 0}, {sr[2], sr[3], 1}}, {asp, 0, 0, 1}, {{dr[0], dr[1], 0}, {dr[2], dr[3], 1}}};
        vkCmdBlitImage(cmd, a->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl,
                       linear && a->f.aspect == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
}

// ---------------- readbacks ----------------
typedef struct { VkBuffer buf; Alloc mem; uint32_t bytes, pitch, row_bytes, rows; uint64_t seq; } Readback;
void *mtlr_tex_readback_start(MtlTex h, int face, int level, uint32_t pitch) {
    Tex *t = tget(h); if (!t || !active || !frames[0].pool) return NULL;
    flush_uploads(); flush_pending(); end_pass(); ensure_cmd();
    uint32_t w = MAX(1u, t->d.width >> level), hh = MAX(1u, t->d.height >> level);
    Readback *r = calloc(1, sizeof *r);
    r->row_bytes = (w + t->f.block - 1) / t->f.block * t->f.bytes; r->rows = (hh + t->f.block - 1) / t->f.block; r->pitch = pitch;
    r->bytes = r->row_bytes * r->rows;
    r->buf = make_buffer(r->bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &r->mem);
    transition(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c = {0, 0, 0, {t->f.aspect == 1 ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT, (uint32_t)level, t->cube ? (uint32_t)face : 0, 1}, {0, 0, 0}, {w, hh, 1}};
    vkCmdCopyImageToBuffer(cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r->buf, 1, &c);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    r->seq = committed_seq + 1;
    return r;
}
void mtlr_tex_readback_free(void *rb) {
    Readback *r = rb; if (!r) return;
    defer_free(2, (uint64_t)(uintptr_t)r->buf, &r->mem);
    free(r);
}
void mtlr_wait_seq(uint64_t s);
void mtlr_tex_readback_finish(void *rb, void *dst) {
    Readback *r = rb; if (!r) return;
    mtlr_wait_seq(r->seq);
    for (uint32_t y = 0; y < r->rows; y++) memcpy((uint8_t *)dst + (size_t)y * r->pitch, (uint8_t *)r->mem.map + (size_t)y * r->row_bytes, MIN(r->pitch, r->row_bytes));
    mtlr_tex_readback_free(r);
}
void mtlr_tex_download(MtlTex h, int face, int level, void *dst, uint32_t pitch) {
    void *r = mtlr_tex_readback_start(h, face, level, pitch);
    if (r) mtlr_tex_readback_finish(r, dst);
}

// ---------------- fences ----------------
uint64_t mtlr_fence(void) { if (!active) return 0; submit(NULL, NULL); return committed_seq; }
uint64_t mtlr_seq_now(void) { return committed_seq + 1; }
int mtlr_fence_done(uint64_t f) { if (active) poll_subs(); return __atomic_load_n(&completed_seq, __ATOMIC_ACQUIRE) >= f; }
void mtlr_wait_seq(uint64_t s) {
    if (!active || !s || mtlr_fence_done(s)) return;
    if (s > committed_seq) submit(NULL, NULL);
    wait_seq_gpu(s);
}
void mtlr_wait_idle(void) { if (!active) return; submit(NULL, NULL); wait_seq_gpu(committed_seq); }

// ---------------- output ----------------
static uint32_t win_hwnd; static void *win; static VkSurfaceKHR surface; static VkSwapchainKHR swapchain;
static VkImage *sc_img; static uint32_t sc_n; static VkExtent2D sc_ext; static VkFormat sc_fmt;
static VkImageLayout *sc_layout;
static VkSemaphore sem_acquire[FRAMES], sem_done[FRAMES];
static MtlTex backbuf;
static int sc_dirty;
static void swapchain_create(void) {
    if (!surface) return;
    vkDeviceWaitIdle(dev);
    VkSurfaceCapabilitiesKHR caps; vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps);
    uint32_t nf = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &nf, NULL);
    VkSurfaceFormatKHR *fs = calloc(nf ? nf : 1, sizeof *fs); vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &nf, fs);
    VkSurfaceFormatKHR sf = fs[0];
    for (uint32_t i = 0; i < nf; i++) if (fs[i].format == VK_FORMAT_B8G8R8A8_UNORM || fs[i].format == VK_FORMAT_R8G8B8A8_UNORM) { sf = fs[i]; break; }
    free(fs);
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == UINT32_MAX) { uint32_t w = 0, h = 0; rt_sdl_window_pixels(win, &w, &h); ext.width = w; ext.height = h; }
    if (!ext.width || !ext.height) return;
    uint32_t n = MAX(caps.minImageCount, 3u); if (caps.maxImageCount && n > caps.maxImageCount) n = caps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR ca = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR :
                                     (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR : VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    VkSwapchainKHR old = swapchain;
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, NULL, 0, surface, n, sf.format, sf.colorSpace, ext, 1,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
        (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform,
        ca, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE, old};
    VkResult r = vkCreateSwapchainKHR(dev, &ci, NULL, &swapchain);
    if (old) vkDestroySwapchainKHR(dev, old, NULL);
    if (r != VK_SUCCESS) { rt_log("[vk] swapchain %ux%u: %d", ext.width, ext.height, (int)r); swapchain = VK_NULL_HANDLE; return; }
    vkGetSwapchainImagesKHR(dev, swapchain, &sc_n, NULL);
    sc_img = realloc(sc_img, sizeof *sc_img * sc_n); sc_layout = realloc(sc_layout, sizeof *sc_layout * sc_n);
    vkGetSwapchainImagesKHR(dev, swapchain, &sc_n, sc_img);
    for (uint32_t i = 0; i < sc_n; i++) sc_layout[i] = VK_IMAGE_LAYOUT_UNDEFINED;
    sc_ext = ext; sc_fmt = sf.format; sc_dirty = 0;
    rt_log("[vk] swapchain %ux%u, %u images, format %d, transform %x", ext.width, ext.height, sc_n, (int)sf.format, (unsigned)caps.currentTransform);
}
// Android reports SUBOPTIMAL for every frame when the image isn't pre-rotated (the compositor rotates it): recreate the
// swapchain only when the size really changed
static int extent_changed(void) {
    VkSurfaceCapabilitiesKHR caps; vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps);
    return caps.currentExtent.width != UINT32_MAX && (caps.currentExtent.width != sc_ext.width || caps.currentExtent.height != sc_ext.height);
}
void mtlr_set_window(uint32_t hwnd, int w, int h) {
    if (!active) return;
    if (!frames[0].pool) {
        frames_init();
        ring_align = (uint32_t)MAX(props.limits.minUniformBufferOffsetAlignment, 16);
        for (int i = 0; i < FRAMES; i++) {
            VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vkCreateSemaphore(dev, &si, NULL, &sem_acquire[i]); vkCreateSemaphore(dev, &si, NULL, &sem_done[i]);
        }
        static const uint8_t types[3] = {MTLR_TEX_2D, MTLR_TEX_CUBE, MTLR_TEX_3D};
        for (int i = 0; i < 3; i++) {
            MtlTexDesc d = {types[i], 1, 1, MTLR_USE_SAMPLE, 0, MTLR_PF_RGBA8, 1, 1, 1};
            dummy[i] = mtlr_tex_create(&d);
            Tex *x = tget(dummy[i]); ensure_cmd(); transition(x, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue z = {{0, 0, 0, 0}}; VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, x->layers};
            vkCmdClearColorImage(cmd, x->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &rr);
            transition(x, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }
    if (hwnd != win_hwnd || !surface) {
        win_hwnd = hwnd;
        win = rt_sdl_window_of(hwnd);
        if (surface) { vkDeviceWaitIdle(dev); if (swapchain) vkDestroySwapchainKHR(dev, swapchain, NULL); swapchain = VK_NULL_HANDLE; vkDestroySurfaceKHR(inst, surface, NULL); surface = VK_NULL_HANDLE; }
        uint64_t s = 0;
        if (win && rt_sdl_vulkan_surface(win, inst, &s)) {
            surface = (VkSurfaceKHR)(uintptr_t)s;
            VkBool32 ok = 0; vkGetPhysicalDeviceSurfaceSupportKHR(phys, qfam, surface, &ok);
            if (!ok) rt_log("[vk] the graphics queue can't present to this window");
        } else rt_log("[vk] no window for %08x: rendering without output", hwnd);
        swapchain_create();
    }
    MtlTexDesc d = {MTLR_TEX_2D, 1, 1, MTLR_USE_TARGET | MTLR_USE_SAMPLE, 0, MTLR_PF_BGRA8, (uint32_t)w, (uint32_t)h, 1};
    if (backbuf) mtlr_tex_destroy(backbuf);
    backbuf = mtlr_tex_create(&d);
    rt_log("[vk] output %dx%d on window %08x", w, h, hwnd);
}
MtlTex mtlr_backbuffer(void) { return backbuf; }
void mtlr_set_gamma(const uint16_t ramp[768]) {
    int identity = 1; for (int i = 0; i < 256; i++) if (abs((int)ramp[i] - i * 257) > 512) identity = 0;
    static int n; if (!identity && n++ < 3) rt_log("[vk] gamma ramp ignored (not implemented)");
}
static void next_frame(void) {
    frame_no++;
    fi = (fi + 1) % FRAMES;
    Frame *f = &frames[fi];
    wait_seq_gpu(f->last_seq);
    collect_garbage(f);
    vkResetCommandPool(dev, f->pool, 0); f->ucb = 0;
    for (int i = 0; i < f->ndp; i++) vkResetDescriptorPool(dev, f->dpools[i], 0);
    f->udp = 0; f->ring_pos = 0;
    st.consts_off[0] = st.consts_off[1] = 0;
}
void mtlr_present(int interval) {
    (void)interval;
    if (!active || !backbuf) return;
    flush_uploads(); flush_pending();
    ensure_cmd(); end_pass();
    Tex *b = tget(backbuf);
    uint32_t idx = UINT32_MAX;
    VkSemaphore acq = sem_acquire[fi], done = sem_done[fi];
    if (sc_dirty) swapchain_create();
    double tp0 = now_ms();
    if (swapchain) {
        VkResult r = vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, acq, VK_NULL_HANDLE, &idx);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { submit(NULL, NULL); swapchain_create(); idx = UINT32_MAX; }
        else if (r < 0) { static int n; if (n++ < 5) rt_log("[vk] acquire: %d", (int)r); idx = UINT32_MAX; }
        else if (r == VK_SUBOPTIMAL_KHR) sc_dirty = extent_changed();
    }
    if (idx != UINT32_MAX) {
        ensure_cmd();
        transition(b, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, sc_img[idx], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
        VkClearColorValue black = {{0, 0, 0, 1}}; VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        // the game's frame, scaled to fit with its aspect kept
        float sx = (float)sc_ext.width / b->d.width, sy = (float)sc_ext.height / b->d.height, s = MIN(sx, sy);
        int dw = (int)(b->d.width * s + 0.5f), dh = (int)(b->d.height * s + 0.5f);
        int ox = ((int)sc_ext.width - dw) / 2, oy = ((int)sc_ext.height - dh) / 2;
        if (dw != (int)sc_ext.width || dh != (int)sc_ext.height) vkCmdClearColorImage(cmd, sc_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rr);
        VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int)b->d.width, (int)b->d.height, 1}},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{ox, oy, 0}, {ox + dw, oy + dh, 1}}};
        vkCmdBlitImage(cmd, b->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; ib.dstAccessMask = 0;
        ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; ib.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
        submit(acq, done);
        VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &done, 1, &swapchain, &idx, NULL};
        VkResult r = vkQueuePresentKHR(queue, &pi);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) sc_dirty = 1;
        else if (r == VK_SUBOPTIMAL_KHR) sc_dirty = extent_changed();
    } else submit(NULL, NULL);
    t_present += now_ms() - tp0;
    dbg[4]++;
    if (dbg[4] % 600 == 0) save_pipeline_cache();
    if (dbg[4] % 120 == 0) {
        static double t0; double t = now_ms();
        rt_log("[vk] last 120 frames: %.1f fps, draws %d, skipped %d, passes %d, clears %d, pipelines built %d (%.0f ms); per frame: "
               "%.2f ms in draws, %.2f ms waiting for the GPU, %.2f ms acquire+present",
               t0 ? 120000.0 / (t - t0) : 0, dbg[0], dbg[1], dbg[2], dbg[3], pso_built, pso_ms, t_draw / 120, t_gpu_wait / 120, t_present / 120);
        if (prof > 0) rt_log("[vk]   draws, ms per frame: passes/transitions %.2f, pipeline %.2f, dynamic state %.2f, descriptors+constants %.2f",
                             t_sect[0] / 120, t_sect[1] / 120, t_sect[2] / 120, t_sect[3] / 120);
        memset(t_sect, 0, sizeof t_sect);
        t0 = t; memset(dbg, 0, sizeof dbg); pso_built = 0; pso_ms = 0; t_draw = t_gpu_wait = t_present = 0;
    }
    next_frame();
}

// ---------------- not implemented on Vulkan (Metal-only features) ----------------
void mtlr_set_msaa(int n) { (void)n; }
int mtlr_msaa(void) { return 1; }
int mtlr_msaa_supported(int n) { return n <= 1; }
void mtlr_set_fxaa(int on) { (void)on; }
int mtlr_fxaa_on(void) { return 0; }
void mtlr_set_pace(double hz) { (void)hz; }
double mtlr_pace_hz(void) { return 0; }
void mtlr_set_mfx(int on) { (void)on; }
int mtlr_mfx_on(void) { return 0; }
int mtlr_mfx_supported(void) { return 0; }
void mtlr_mfx_jsign(float s) { (void)s; }
void mtlr_mfx_mvsign(float s) { (void)s; }
void mtlr_mfx_debug(int on) { (void)on; }
MtlTex mtlr_mfx_upscale(MtlTex color, MtlTex depth, uint32_t out_w, uint32_t out_h, float jx, float jy, const float inv_cur[16], const float prev[16], int reset) {
    (void)color; (void)depth; (void)out_w; (void)out_h; (void)jx; (void)jy; (void)inv_cur; (void)prev; (void)reset; return 0;
}
void mtlr_mv_next(const float prev[256 * 4], const uint32_t *vs_tokens, uint32_t ntok) { (void)prev; (void)vs_tokens; (void)ntok; }
void mtlr_mv_reset(void) {}
void mtlr_frame_stats(double *pso_ms_, int *pso_n_, double *drawable_ms) { *pso_ms_ = 0; *pso_n_ = 0; *drawable_ms = 0; }
void mtlr_prewarm(void) {}
void mtlr_speculate(uint32_t vs, uint32_t ps, uint32_t layout, int rank) { (void)vs; (void)ps; (void)layout; (void)rank; }
void mtlr_speculate_config(const uint32_t color[4], uint32_t depth, int alpha_test, const MtlBlend blend[4], uint32_t weight) { (void)color; (void)depth; (void)alpha_test; (void)blend; (void)weight; }
int mtlr_speculated(void) { return 0; }
void mtlr_lookahead_begin(void) {}
int mtlr_lookahead_end(void) { return 0; }
double mtlr_gpu_ms(void) { return 0; }
void mtlr_drain_pool(void) {}
void mtlr_debug_dump(const char *dir) { (void)dir; }
