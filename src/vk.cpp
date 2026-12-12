// X11 表面头要 Xlib 的 Display/Window 类型，且必须在 vk.hpp（会带出 volk.h，
// volk.h 自己就会 include vulkan_xlib.h）之前包含
// Xlib 有个 typedef Window 与本工程同名，临时改名。
#include <vulkan/vulkan.h>
#ifdef _WIN32
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#else
#define Window XWindow
#include <X11/Xlib.h>
#include <vulkan/vulkan_xlib.h>
#undef Window
#endif

#include "vk.hpp"
#include "window.hpp"
#include "version.hpp"
#include "platform.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef __linux__
// Vulkan 不接管 Xlib Display 的所有权，留一份在 shutdown 里销毁 surface 之后关闭。
static void* g_xDisplay = nullptr;
#endif

// 窗口表面扩展按平台不同：Windows 用 win32 版，Linux(X11) 用 xlib 版
#ifdef _WIN32
static const char* kSurfaceExt = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
#else
static const char* kSurfaceExt = VK_KHR_XLIB_SURFACE_EXTENSION_NAME;
#endif

static const char* kInstanceExts[] = {
    VK_KHR_SURFACE_EXTENSION_NAME,
    kSurfaceExt,
};
static const char* kDeviceExts[] = {
    VK_KHR_SWAPCHAIN_EXTENSION_NAME,
};

// GPU 与驱动信息（启动时打印到控制台）
static const char* deviceTypeName(VkPhysicalDeviceType t) {
    switch (t) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:  return "Discrete (独立显卡)";
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "Integrated (核显/集显)";
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:   return "Virtual (虚拟)";
        case VK_PHYSICAL_DEVICE_TYPE_CPU:           return "CPU (软件渲染)";
        default:                                    return "Other";
    }
}

// 菜单按钮用的简短类型名。
static const char* deviceTypeShort(VkPhysicalDeviceType t) {
    switch (t) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return "独立显卡";
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "核显";
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return "虚拟GPU";
        case VK_PHYSICAL_DEVICE_TYPE_CPU:            return "软件渲染";
        default:                                     return "其他";
    }
}

static const char* vendorName(uint32_t vid) {
    switch (vid) {
        case 0x10DE: return "NVIDIA";
        case 0x1002: return "AMD";
        case 0x8086: return "Intel";
        case 0x13B5: return "Arm";
        case 0x1014: return "IBM";
        case 0x1AE0: return "Google";
        case 0x5143: return "Qualcomm";
        default:     return "Unknown";
    }
}

static void printDriverVersion(uint32_t vendorID, uint32_t dv) {
    if (vendorID == 0x10DE) { // NVIDIA 的驱动版本自行编码
        printf("        Driver version: %u.%u.%u  (raw 0x%08X)\n",
               (dv >> 22) & 0x1FFu, (dv >> 14) & 0xFFu, dv & 0x3FFFu, dv);
    } else {
        printf("        Driver version (Vulkan): %u.%u.%u  (raw 0x%08X)\n",
               VK_VERSION_MAJOR(dv), VK_VERSION_MINOR(dv), VK_VERSION_PATCH(dv), dv);
    }
}

static void printDeviceInfo(int index, VkPhysicalDevice d, bool usable) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(d, &p);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(d, &mp);
    VkPhysicalDeviceFeatures ft;
    vkGetPhysicalDeviceFeatures(d, &ft);

    VkDeviceSize deviceLocal = 0;   // 各设备本地堆之和（独显显存）
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
        if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            deviceLocal += mp.memoryHeaps[i].size;

    printf("  ----------------------------------------------------------\n");
    printf("  GPU [%d]: %s\n", index, p.deviceName);
    printf("      Type             : %s\n", deviceTypeName(p.deviceType));
    printf("      Vendor           : %s (0x%04X)  Device 0x%04X\n",
           vendorName(p.vendorID), p.vendorID, p.deviceID);
    printDriverVersion(p.vendorID, p.driverVersion);
    printf("        Vulkan API     : %u.%u.%u\n",
           VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion));
    printf("        Dedicated VRAM : %.0f MB\n", (double)deviceLocal / (1024.0 * 1024.0));
    printf("        Memory heaps   : %u\n", mp.memoryHeapCount);
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++) {
        printf("          heap %u      : %.0f MB  %s\n", i,
               (double)mp.memoryHeaps[i].size / (1024.0 * 1024.0),
               (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                   ? "device-local (VRAM)" : "shared/system");
    }
    printf("        Limits         : maxImage2D=%ux%u  maxAnisotropy=%.1f  maxSamples=0x%X\n",
           p.limits.maxImageDimension2D, p.limits.maxImageDimension2D,
           p.limits.maxSamplerAnisotropy, p.limits.framebufferColorSampleCounts);
    printf("        Features       : anisotropy=%s  tessellation=%s  geometryShader=%s\n",
           ft.samplerAnisotropy ? "yes" : "no", ft.tessellationShader ? "yes" : "no",
           ft.geometryShader ? "yes" : "no");
    printf("        Usable for rendering: %s\n", usable ? "yes" : "no");
    printf("  ----------------------------------------------------------\n");
}

bool VkCtx::init(Window& win, int w, int h) {
    if (volkInitialize() != VK_SUCCESS) {
        lastError = "volkInitialize failed";
        return false;
    }

    // 实例
    uint32_t instExtCount = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &instExtCount, nullptr);
    std::vector<VkExtensionProperties> instExts(instExtCount);
    vkEnumerateInstanceExtensionProperties(nullptr, &instExtCount, instExts.data());

    std::vector<const char*> enabledExts;
    for (const char* e : kInstanceExts) {
        for (auto& p : instExts)
            if (strcmp(p.extensionName, e) == 0) enabledExts.push_back(e);
    }

    uint32_t layerCount = 0;
    vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
    std::vector<VkLayerProperties> layers(layerCount);
    vkEnumerateInstanceLayerProperties(&layerCount, layers.data());
    bool hasValidation = false;
    for (auto& l : layers)
        if (strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) hasValidation = true;

    VkApplicationInfo app = {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "Opencraft";
    app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app.pEngineName = "Opencraft";
    app.apiVersion = VK_API_VERSION_1_1;

    hasValidation = hasValidation && (getenv("VULKAN_VALIDATION") != nullptr);
    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = (uint32_t)enabledExts.size();
    ici.ppEnabledExtensionNames = enabledExts.empty() ? nullptr : enabledExts.data();
    if (hasValidation) {
        const char* v = "VK_LAYER_KHRONOS_validation";
        ici.enabledLayerCount = 1;
        ici.ppEnabledLayerNames = &v;
    }

    VkResult rci = vkCreateInstance(&ici, nullptr, &instance);
    if (rci != VK_SUCCESS) {
        fprintf(stderr, "[vk] vkCreateInstance failed (%d)\n", (int)rci);
        lastError = "vkCreateInstance failed";
        return false;
    }
    volkLoadInstance(instance);

    // 窗口表面（Win32 / X11 两套创建流程）
#ifdef _WIN32
    VkWin32SurfaceCreateInfoKHR sci = {};
    sci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    sci.hwnd = (HWND)win.hwnd();
    sci.hinstance = GetModuleHandleA(nullptr);
    if (vkCreateWin32SurfaceKHR(instance, &sci, nullptr, &surface) != VK_SUCCESS) {
        lastError = "surface creation failed";
        return false;
    }
#else
    VkXlibSurfaceCreateInfoKHR sci = {};
    sci.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
    sci.dpy = XOpenDisplay(nullptr);
    // Vulkan 不接管 Display 的所有权，要自己留一份，在 surface 销毁后关闭。
    g_xDisplay = sci.dpy;
    sci.window = (::XWindow)(uintptr_t)win.hwnd();
    if (vkCreateXlibSurfaceKHR(instance, &sci, nullptr, &surface) != VK_SUCCESS) {
        lastError = "Xlib surface creation failed";
        if (sci.dpy) XCloseDisplay(sci.dpy);
        return false;
    }
#endif

    // 物理设备
    uint32_t devCount = 0;
    vkEnumeratePhysicalDevices(instance, &devCount, nullptr);
    if (devCount == 0) {
        lastError = "no physical device";
        return false;
    }
    std::vector<VkPhysicalDevice> devices(devCount);
    vkEnumeratePhysicalDevices(instance, &devCount, devices.data());

    // 配置文件里残留的序号可能超出当前设备数（换机器/拔了显卡），回落为自动
    if (desiredGpuIndex >= (int)devCount) {
        fprintf(stderr, "[vk] gpuIndex %d 超出设备数 (%u)，回落为自动选择\n",
                desiredGpuIndex, devCount);
        desiredGpuIndex = -1;
    }

    printf("\n");
    printf("======================================================================\n");
    printf(" Opencraft %s - Graphics / GPU information\n", version::full().c_str());
    printf("======================================================================\n");
    printf(" Vulkan instance API      : %u.%u.%u\n",
           VK_VERSION_MAJOR(app.apiVersion), VK_VERSION_MINOR(app.apiVersion), VK_VERSION_PATCH(app.apiVersion));
    printf(" Detected physical devices: %u\n", devCount);

    int bestScore = -1;
    int bestIndex = -1;
    uint32_t bestGfxFamily = 0;
    bool foundDiscrete = false;
    for (uint32_t di = 0; di < devCount; di++) {
        VkPhysicalDevice d = devices[di];
        vkGetPhysicalDeviceProperties(d, &props);
        uint32_t qfCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qfCount, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qfCount);
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qfCount, qfs.data());
        bool hasGfx = false, hasSwap = false;
        uint32_t gfxFamily = 0;
        for (uint32_t i = 0; i < qfCount; i++) {
            if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                VkBool32 support = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(d, i, surface, &support);
                if (support) { hasGfx = true; gfxFamily = i; break; }
            }
        }
        uint32_t extCount = 0;
        vkEnumerateDeviceExtensionProperties(d, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> exts(extCount);
        vkEnumerateDeviceExtensionProperties(d, nullptr, &extCount, exts.data());
        for (auto& e : exts)
            if (strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) hasSwap = true;
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) foundDiscrete = true;
        int score = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 100 : 50);
        printDeviceInfo((int)di, d, hasGfx && hasSwap);
        bool usable = hasGfx && hasSwap;
        // 供菜单显卡选择展示。
        {
            GpuInfo gi;
            gi.name = props.deviceName;
            gi.type = deviceTypeShort(props.deviceType);
            gi.usable = usable;
            gi.discrete = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
            VkPhysicalDeviceMemoryProperties mp;
            vkGetPhysicalDeviceMemoryProperties(d, &mp);
            for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
                if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                    gi.vramMB += (uint64_t)(mp.memoryHeaps[i].size / (1024 * 1024));
            gpus.push_back(gi);
        }
        if (desiredGpuIndex >= 0) {
            // 按枚举序号强制指定设备。
            if ((int)di == desiredGpuIndex) {
                if (usable) { phys = d; bestGfxFamily = gfxFamily; bestIndex = (int)di; bestScore = score; }
            }
        } else if (usable && score > bestScore) {
            phys = d;
            bestGfxFamily = gfxFamily;
            bestIndex = (int)di;
            bestScore = score;
        }
    }
    if (phys == VK_NULL_HANDLE) {
        lastError = desiredGpuIndex >= 0 ? "requested GPU index not usable" : "no suitable device";
        return false;
    }
    graphicsFamily = bestGfxFamily;   // 实际选中设备的队列族
    activeGpuIndex = bestIndex;
    vkGetPhysicalDeviceProperties(phys, &props);
    printf("\n -> Using GPU [%d]: %s (%s)\n", bestIndex, props.deviceName,
           deviceTypeName(props.deviceType));
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
        if (foundDiscrete) {
            printf(" [warn] This machine also has a discrete GPU, but it is not being used.\n");
            printf("        If Vulkan renders on the integrated GPU, fix the driver and/or set the\n");
            printf("        per-app graphics preference to 'High performance' (Windows Display Settings\n");
            printf("        or the NVIDIA Control Panel), or force it with --gpu-index N.\n");
        } else {
            printf(" [note] Only an integrated GPU is exposed to Vulkan. If you expect a discrete card,\n");
            printf("        the GPU driver is likely not fully/correctly installed.\n");
        }
    }
    printf("======================================================================\n\n");
    fflush(stdout);

    // 逻辑设备
    uint32_t qfCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qfCount);
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, qfs.data());

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = graphicsFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkPhysicalDeviceFeatures feats = {};
    feats.samplerAnisotropy = VK_TRUE;
    feats.fillModeNonSolid = VK_TRUE;

    VkDeviceCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &feats;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = kDeviceExts;
    if (vkCreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS) {
        lastError = "vkCreateDevice failed";
        return false;
    }
    volkLoadDevice(device);
    vkGetDeviceQueue(device, graphicsFamily, 0, &graphics);
    present = graphics;

    depthFormat = pickDepthFormat();
    selectSwapFormat();

    // 渲染通道（只建一次：格式稳定，不随缩放重建）
    VkAttachmentDescription color = {};
    color.format = swapFormat;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentDescription depth = {};
    depth.format = depthFormat;
    depth.samples = VK_SAMPLE_COUNT_1_BIT;
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference colorRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;
    subpass.pDepthStencilAttachment = &depthRef;

    VkSubpassDependency dep = {};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    VkAttachmentDescription atts[2] = {color, depth};
    VkRenderPassCreateInfo rpi = {};
    rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpi.attachmentCount = 2;
    rpi.pAttachments = atts;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 1;
    rpi.pDependencies = &dep;
    if (vkCreateRenderPass(device, &rpi, nullptr, &renderPass) != VK_SUCCESS) {
        lastError = "render pass creation failed";
        return false;
    }

    // UI 的"显示空间"通道：颜色附件是一张 UNORM 副本，进场前把交换链图像原样拷进来
    //（loadOp=LOAD，场景像素保留），画完再拷回去。sRGB 目标上做半透明混合会被硬件
    // 解到线性空间，UI 面板比原版浅一截；换个 UNORM 目标就回到显示空间混合。
    // 交换链不是 sRGB 格式时不建，UI 照旧画在主通道里，行为不变。
    if (swapFormat == VK_FORMAT_B8G8R8A8_SRGB || swapFormat == VK_FORMAT_R8G8B8A8_SRGB) {
        uiFormat = (swapFormat == VK_FORMAT_B8G8R8A8_SRGB) ? VK_FORMAT_B8G8R8A8_UNORM
                                                          : VK_FORMAT_R8G8B8A8_UNORM;
        VkAttachmentDescription ua = {};
        ua.format = uiFormat;
        ua.samples = VK_SAMPLE_COUNT_1_BIT;
        ua.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ua.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ua.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ua.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        ua.initialLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ua.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

        VkAttachmentReference ur = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription us = {};
        us.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        us.colorAttachmentCount = 1;
        us.pColorAttachments = &ur;

        VkSubpassDependency ud = {};
        ud.srcSubpass = VK_SUBPASS_EXTERNAL;
        ud.dstSubpass = 0;
        ud.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        ud.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        ud.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ud.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        VkRenderPassCreateInfo upi = {};
        upi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        upi.attachmentCount = 1;
        upi.pAttachments = &ua;
        upi.subpassCount = 1;
        upi.pSubpasses = &us;
        upi.dependencyCount = 1;
        upi.pDependencies = &ud;
        if (vkCreateRenderPass(device, &upi, nullptr, &uiPass) != VK_SUCCESS) {
            uiPass = VK_NULL_HANDLE;
            fprintf(stderr, "[vk] UI 显示空间通道创建失败，UI 将继续画在主通道上\n");
        }
    }

    VkCommandPoolCreateInfo cpci = {};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.queueFamilyIndex = graphicsFamily;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (vkCreateCommandPool(device, &cpci, nullptr, &cmdPool) != VK_SUCCESS) {
        lastError = "command pool failed";
        return false;
    }
    cmds.resize(MAX_FRAMES_IN_FLIGHT);
    VkCommandBufferAllocateInfo cbai = {};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = (uint32_t)cmds.size();
    if (vkAllocateCommandBuffers(device, &cbai, cmds.data()) != VK_SUCCESS) {
        lastError = "command buffer alloc failed";
        return false;
    }

    // 同步原语按在飞帧分配，与交换链图像数无关（后者随缩放变化）
    // 每道栅栏初始即为已发出状态。
    frames.resize(MAX_FRAMES_IN_FLIGHT);
    for (Frame& fr : frames) {
        VkSemaphoreCreateInfo sci = {};
        sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        vkCreateSemaphore(device, &sci, nullptr, &fr.avail);
        vkCreateSemaphore(device, &sci, nullptr, &fr.done);
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(device, &fci, nullptr, &fr.fence);
    }

    if (!recreateSwapchain(w, h)) return false;
    ok = true;
    return true;
}

uint32_t VkCtx::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props) const {
    if (useGL) return 0; // GL 回退没有 Vulkan 内存类型，句柄只是索引
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props)
            return i;
    }
    return UINT32_MAX;
}

VkFormat VkCtx::pickDepthFormat() {
    VkFormat candidates[] = {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D24_UNORM_S8_UINT,
                             VK_FORMAT_D16_UNORM};
    for (VkFormat f : candidates) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(phys, f, &p);
        if (p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
            return f;
    }
    return VK_FORMAT_D32_SFLOAT;
}

void VkCtx::selectSwapFormat() {
    uint32_t fmtCount = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmtCount, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmtCount, fmts.data());
    swapFormat = VK_FORMAT_B8G8R8A8_UNORM;
    for (auto& f : fmts) {
        if (f.format == VK_FORMAT_B8G8R8A8_SRGB) { swapFormat = VK_FORMAT_B8G8R8A8_SRGB; break; }
        else if (f.format == VK_FORMAT_B8G8R8A8_UNORM) swapFormat = VK_FORMAT_B8G8R8A8_UNORM;
    }
}

void VkCtx::destroySwapchainObjects() {
    vkDeviceWaitIdle(device);
    for (auto fb : uiFramebuffers) vkDestroyFramebuffer(device, fb, nullptr);
    uiFramebuffers.clear();
    for (auto v : uiViews) vkDestroyImageView(device, v, nullptr);
    uiViews.clear();
    for (auto i : uiImages) vkDestroyImage(device, i, nullptr);
    uiImages.clear();
    for (auto m : uiMems) vkFreeMemory(device, m, nullptr);
    uiMems.clear();
    for (auto fb : framebuffers) vkDestroyFramebuffer(device, fb, nullptr);
    framebuffers.clear();
    for (auto v : swapViews) vkDestroyImageView(device, v, nullptr);
    swapViews.clear();
    if (swapchain) vkDestroySwapchainKHR(device, swapchain, nullptr);
    swapchain = VK_NULL_HANDLE;
}

void VkCtx::createDepth() {
    VkImageCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = depthFormat;
    ici.extent = {extent.width, extent.height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device, &ici, nullptr, &depthImage) != VK_SUCCESS) return;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(device, depthImage, &mr);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(device, &ai, nullptr, &depthMem) != VK_SUCCESS) return;
    vkBindImageMemory(device, depthImage, depthMem, 0);
    VkImageViewCreateInfo vci = {};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = depthImage;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = depthFormat;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.layerCount = 1;
    vkCreateImageView(device, &vci, nullptr, &depthView);
}

void VkCtx::destroyDepth() {
    if (depthView) vkDestroyImageView(device, depthView, nullptr);
    if (depthImage) vkDestroyImage(device, depthImage, nullptr);
    if (depthMem) vkFreeMemory(device, depthMem, nullptr);
    depthView = VK_NULL_HANDLE;
    depthImage = VK_NULL_HANDLE;
    depthMem = VK_NULL_HANDLE;
}

bool VkCtx::recreateSwapchain(int w, int h) {
    if (useGL) { extent = { (uint32_t)w, (uint32_t)h }; gfxOnResize(*this, w, h); return true; }
    vkDeviceWaitIdle(device);
    destroySwapchainObjects();
    destroyDepth();

    extent = {std::max(1u, (uint32_t)w), std::max(1u, (uint32_t)h)};
    selectSwapFormat();

    VkSurfaceCapabilitiesKHR caps = {};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps) != VK_SUCCESS) {
        lastError = "surface capabilities query failed";
        return false;
    }
    uint32_t imgCount = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && imgCount > caps.maxImageCount) imgCount = caps.maxImageCount;

    VkSwapchainCreateInfoKHR sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surface;
    sci.minImageCount = imgCount;
    sci.imageFormat = swapFormat;
    sci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = vsync ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
    sci.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(device, &sci, nullptr, &swapchain) != VK_SUCCESS) {
        return false;
    }

    vkGetSwapchainImagesKHR(device, swapchain, &imgCount, nullptr);
    swapImages.resize(imgCount);
    vkGetSwapchainImagesKHR(device, swapchain, &imgCount, swapImages.data());

    for (VkImage img : swapImages) {
        VkImageViewCreateInfo vci = {};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = img;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = swapFormat;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        VkImageView view;
        vkCreateImageView(device, &vci, nullptr, &view);
        swapViews.push_back(view);
    }

    createDepth();

    // UI 显示空间段的中间图：每张交换链图像配一张，格式是 UNORM（跟交换链同宽同高，
    // 方便整图拷贝）。失败就整体放弃这一段，UI 退回主通道。
    if (uiPass) {
        bool okUI = true;
        for (size_t i = 0; i < swapImages.size() && okUI; i++) {
            VkImage uimg = VK_NULL_HANDLE;
            VkDeviceMemory umem = VK_NULL_HANDLE;
            VkImageView uview = VK_NULL_HANDLE;
            VkFramebuffer ufb = VK_NULL_HANDLE;

            VkImageCreateInfo ici = {};
            ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = uiFormat;
            ici.extent = {extent.width, extent.height, 1};
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            okUI = vkCreateImage(device, &ici, nullptr, &uimg) == VK_SUCCESS;

            if (okUI) {
                VkMemoryRequirements mr;
                vkGetImageMemoryRequirements(device, uimg, &mr);
                VkMemoryAllocateInfo ai = {};
                ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                ai.allocationSize = mr.size;
                ai.memoryTypeIndex = findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                okUI = ai.memoryTypeIndex != UINT32_MAX &&
                       vkAllocateMemory(device, &ai, nullptr, &umem) == VK_SUCCESS;
                if (okUI) okUI = vkBindImageMemory(device, uimg, umem, 0) == VK_SUCCESS;
            }
            if (okUI) {
                VkImageViewCreateInfo vci = {};
                vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                vci.image = uimg;
                vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                vci.format = uiFormat;
                vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                vci.subresourceRange.levelCount = 1;
                vci.subresourceRange.layerCount = 1;
                okUI = vkCreateImageView(device, &vci, nullptr, &uview) == VK_SUCCESS;
            }
            if (okUI) {
                VkFramebufferCreateInfo fci = {};
                fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
                fci.renderPass = uiPass;
                fci.width = extent.width;
                fci.height = extent.height;
                fci.layers = 1;
                fci.attachmentCount = 1;
                fci.pAttachments = &uview;
                okUI = vkCreateFramebuffer(device, &fci, nullptr, &ufb) == VK_SUCCESS;
            }
            if (okUI) {
                uiImages.push_back(uimg);
                uiMems.push_back(umem);
                uiViews.push_back(uview);
                uiFramebuffers.push_back(ufb);
            } else {
                if (ufb) vkDestroyFramebuffer(device, ufb, nullptr);
                if (uview) vkDestroyImageView(device, uview, nullptr);
                if (uimg) vkDestroyImage(device, uimg, nullptr);
                if (umem) vkFreeMemory(device, umem, nullptr);
            }
        }
        if (!okUI) {
            fprintf(stderr, "[vk] UI 显示空间中间图创建失败，UI 继续画在主通道上\n");
            for (auto fb : uiFramebuffers) vkDestroyFramebuffer(device, fb, nullptr);
            uiFramebuffers.clear();
            for (auto v : uiViews) vkDestroyImageView(device, v, nullptr);
            uiViews.clear();
            for (auto i : uiImages) vkDestroyImage(device, i, nullptr);
            uiImages.clear();
            for (auto m : uiMems) vkFreeMemory(device, m, nullptr);
            uiMems.clear();
        }
    }

    for (size_t i = 0; i < swapImages.size(); i++) {
        VkFramebufferCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = renderPass;
        fci.width = extent.width;
        fci.height = extent.height;
        fci.layers = 1;
        VkImageView fbs[2] = {swapViews[i], depthView};
        fci.attachmentCount = 2;
        fci.pAttachments = fbs;
        VkFramebuffer fb;
        vkCreateFramebuffer(device, &fci, nullptr, &fb);
        framebuffers.push_back(fb);
    }
    return true;
}

bool VkCtx::acquireNext(Frame& f, uint32_t& imageIndex) {
    if (useGL) { imageIndex = 0; return true; }
    vkWaitForFences(device, 1, &f.fence, VK_TRUE, UINT64_MAX);
    imageIndex = 0;
    VkResult r = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, f.avail, VK_NULL_HANDLE, &imageIndex);
    // 除 SUCCESS 与 SUBOPTIMAL 外，imageIndex 都不一定被写入，调用方会拿它下标访问。
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return false;
    if (vkResetFences(device, 1, &f.fence) != VK_SUCCESS) return false;
    return true;
}

bool VkCtx::presentImage(uint32_t imageIndex, Frame& f, VkCommandBuffer cmd) {
    if (useGL) { gfxSwap(*this); return true; }
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &f.avail;
    si.pWaitDstStageMask = &waitStage;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &f.done;
    if (vkQueueSubmit(graphics, 1, &si, f.fence) != VK_SUCCESS) return false;

    VkPresentInfoKHR pi = {};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &f.done;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain;
    pi.pImageIndices = &imageIndex;
    VkResult r = vkQueuePresentKHR(present, &pi);
    return r != VK_ERROR_OUT_OF_DATE_KHR && r != VK_SUBOPTIMAL_KHR;
}

void VkCtx::shutdown() {
    if (useGL) { gfxShutdown(*this); return; }
    vkDeviceWaitIdle(device);
    destroySwapchainObjects();
    destroyDepth();
    if (renderPass) vkDestroyRenderPass(device, renderPass, nullptr);
    if (uiPass) vkDestroyRenderPass(device, uiPass, nullptr);
    uiPass = VK_NULL_HANDLE;
    for (Frame& f : frames) {
        if (f.avail) vkDestroySemaphore(device, f.avail, nullptr);
        if (f.done) vkDestroySemaphore(device, f.done, nullptr);
        if (f.fence) vkDestroyFence(device, f.fence, nullptr);
    }
    frames.clear();
    if (cmdPool) vkDestroyCommandPool(device, cmdPool, nullptr);
    if (device) vkDestroyDevice(device, nullptr);
    if (surface) vkDestroySurfaceKHR(instance, surface, nullptr);
#ifdef __linux__
    if (g_xDisplay) { XCloseDisplay((Display*)g_xDisplay); g_xDisplay = nullptr; }
#endif
    if (instance) vkDestroyInstance(instance, nullptr);
    device = VK_NULL_HANDLE;
    instance = VK_NULL_HANDLE;
    surface = VK_NULL_HANDLE;
}
// ---- UI 的显示空间段（详见 vk.hpp 声明） -------------------------------------
// 流程：交换链图像（sRGB，场景已画完）整张拷进 UNORM 中间图 → UI 在中间图上按
// 显示空间混合 → 整张拷回交换链 → 布局还原成 PRESENT。sRGB 与 UNORM 属于同一个
// 格式兼容族，vkCmdCopyImage 允许不转换地原样搬字节。
static void UIBarrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to,
                      VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                      VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cb, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

static void UICopyImage(VkCommandBuffer cb, VkImage src, VkImage dst, VkExtent2D extent) {
    VkImageCopy region = {};
    region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.srcSubresource.layerCount = 1;
    region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.dstSubresource.layerCount = 1;
    region.extent = {extent.width, extent.height, 1};
    vkCmdCopyImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

bool gfxVkUISpaceBegin(VkCtx& ctx, VkCommandBuffer cb, uint32_t imageIndex) {
    if (!gfxUISpaceActive(ctx) || imageIndex >= ctx.uiFramebuffers.size() ||
        imageIndex >= ctx.swapImages.size()) {
        return false;
    }
    VkImage swap = ctx.swapImages[imageIndex];
    VkImage ui = ctx.uiImages[imageIndex];

    // 交换链：PRESENT_SRC → TRANSFER_SRC。中间图会被整张覆盖，所以从 UNDEFINED 起。
    UIBarrier(cb, swap, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    UIBarrier(cb, ui, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              0, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    UICopyImage(cb, swap, ui, ctx.extent);

    // 通道的 initialLayout 就是 TRANSFER_DST，跟上面拷贝出来的布局接上了。
    VkRenderPassBeginInfo rp = {};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = ctx.uiPass;
    rp.framebuffer = ctx.uiFramebuffers[imageIndex];
    rp.renderArea.extent = ctx.extent;
    vkCmdBeginRenderPass(cb, &rp, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp = {0.0f, 0.0f, (float)ctx.extent.width, (float)ctx.extent.height, 0.0f, 1.0f};
    vkCmdSetViewport(cb, 0, 1, &vp);
    VkRect2D sc = {{0, 0}, ctx.extent};
    vkCmdSetScissor(cb, 0, 1, &sc);
    return true;
}

void gfxVkUISpaceEnd(VkCtx& ctx, VkCommandBuffer cb, uint32_t imageIndex) {
    if (!gfxUISpaceActive(ctx) || imageIndex >= ctx.uiFramebuffers.size()) return;
    vkCmdEndRenderPass(cb);
    VkImage swap = ctx.swapImages[imageIndex];
    VkImage ui = ctx.uiImages[imageIndex];

    // 通道的 finalLayout 已经是 TRANSFER_SRC，这里只补写→读的可见性。
    UIBarrier(cb, ui, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    UIBarrier(cb, swap, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    UICopyImage(cb, ui, swap, ctx.extent);
    UIBarrier(cb, swap, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
              VK_ACCESS_TRANSFER_WRITE_BIT, 0,
              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
}