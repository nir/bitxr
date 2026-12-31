// Offline test of the overlay in a Direct3D 12 or Vulkan app: a fake OpenXR runtime
// under the layer, real graphics (warp: Direct3D 12 in software). Checks that the overlay
// is submitted as a quad layer of its own, that its picture reaches the swapchain's image,
// and that the debug layer (when installed) has nothing to say.
//   bitxr_overlay.exe <bitxr.dll> [warp|vulkan]     BITXR_CONFIG: an ini with [panel] show=1
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_VULKAN
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>
#include <openxr/openxr_platform.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
int failures = 0;
#define CHECK(c, ...)                      \
    if (!(c)) {                            \
        failures++;                        \
        printf("FAIL %d: ", __LINE__);     \
        printf(__VA_ARGS__);               \
        printf("\n");                      \
    }

bool vulkan = false;
// The few Vulkan calls the test makes, from vulkan-1.dll.
#define VK_CALLS(X)                                                                                              \
    X(CreateInstance) X(EnumerateInstanceLayerProperties) X(EnumeratePhysicalDevices) X(CreateDevice) X(GetDeviceQueue) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) X(CreateImage) X(DestroyImage) \
    X(GetImageMemoryRequirements) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) \
    X(BindBufferMemory) X(CreateBuffer) X(MapMemory) X(CreateCommandPool) X(AllocateCommandBuffers)                \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdCopyImageToBuffer) X(QueueSubmit)         \
    X(QueueWaitIdle) X(DeviceWaitIdle)
#define VK_DECLARE(f) PFN_vk##f vk##f;
VK_CALLS(VK_DECLARE)
VkInstance vkInst;
VkPhysicalDevice vkPhys;
VkDevice vkDev;
VkQueue vkQueue;
VkCommandPool vkPool;
uint32_t vkFamily = 0;
VkPhysicalDeviceMemoryProperties vkMem;

VkDeviceMemory vkAlloc(const VkMemoryRequirements& need, VkMemoryPropertyFlags want) {
    VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mi.allocationSize = need.size;
    for (uint32_t i = 0; i < vkMem.memoryTypeCount; i++)
        if ((need.memoryTypeBits >> i & 1) && (vkMem.memoryTypes[i].propertyFlags & want) == want) {
            mi.memoryTypeIndex = i;
            break;
        }
    VkDeviceMemory m{};
    CHECK(vkAllocateMemory(vkDev, &mi, nullptr, &m) == VK_SUCCESS, "Vulkan memory");
    return m;
}

// Records with f, submits, waits.
template <typename F>
void vkRun(F f) {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, vkPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb{};
    vkAllocateCommandBuffers(vkDev, &ai, &cb);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &bi);
    f(cb);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    vkQueueSubmit(vkQueue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(vkQueue);
}

void vkLayout(VkCommandBuffer cb, VkImage im, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from, b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

bool vkStart() {
    HMODULE lib = LoadLibraryW(L"vulkan-1.dll");
    auto proc = lib ? (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(lib, "vkGetInstanceProcAddr") : nullptr;
    if (!proc) return false;
    vkCreateInstance = (PFN_vkCreateInstance)proc(nullptr, "vkCreateInstance");
    vkEnumerateInstanceLayerProperties = (PFN_vkEnumerateInstanceLayerProperties)proc(nullptr, "vkEnumerateInstanceLayerProperties");
    uint32_t n = 0;
    vkEnumerateInstanceLayerProperties(&n, nullptr);
    std::vector<VkLayerProperties> have(n);
    vkEnumerateInstanceLayerProperties(&n, have.data());
    const char* check = "VK_LAYER_KHRONOS_validation";
    bool validation = false;
    for (auto& l : have) validation |= !strcmp(l.layerName, check);
    printf("Vulkan validation layer %s\n", validation ? "on (its messages go to the output)" : "not installed");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    ii.enabledLayerCount = validation;
    ii.ppEnabledLayerNames = &check;
    if (vkCreateInstance(&ii, nullptr, &vkInst) != VK_SUCCESS) return false;
#define VK_LOAD(f) \
    if (!vk##f) vk##f = (PFN_vk##f)proc(vkInst, "vk" #f);
    VK_CALLS(VK_LOAD)
    n = 1;
    vkEnumeratePhysicalDevices(vkInst, &n, &vkPhys);
    if (!n) return false;
    vkGetPhysicalDeviceMemoryProperties(vkPhys, &vkMem);
    vkGetPhysicalDeviceQueueFamilyProperties(vkPhys, &n, nullptr);
    std::vector<VkQueueFamilyProperties> fam(n);
    vkGetPhysicalDeviceQueueFamilyProperties(vkPhys, &n, fam.data());
    while (vkFamily < n && !(fam[vkFamily].queueFlags & VK_QUEUE_GRAPHICS_BIT)) vkFamily++;
    const float one = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = vkFamily;
    qi.queueCount = 1;
    qi.pQueuePriorities = &one;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    if (vkCreateDevice(vkPhys, &di, nullptr, &vkDev) != VK_SUCCESS) return false;
    vkGetDeviceQueue(vkDev, vkFamily, 0, &vkQueue);
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = vkFamily;
    return vkCreateCommandPool(vkDev, &pi, nullptr, &vkPool) == VK_SUCCESS;
}

VkImage vkMakeImage(int w, int h) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_SRGB;
    ci.extent = {uint32_t(w), uint32_t(h), 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage im{};
    CHECK(vkCreateImage(vkDev, &ci, nullptr, &im) == VK_SUCCESS, "Vulkan image");
    VkMemoryRequirements need{};
    vkGetImageMemoryRequirements(vkDev, im, &need);
    vkBindImageMemory(vkDev, im, vkAlloc(need, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0);
    vkRun([&](VkCommandBuffer cb) { vkLayout(cb, im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); });
    return im;
}

std::vector<uint32_t> vkReadBack(VkImage im, int w, int h) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = VkDeviceSize(w) * h * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buf{};
    vkCreateBuffer(vkDev, &bi, nullptr, &buf);
    VkMemoryRequirements need{};
    vkGetBufferMemoryRequirements(vkDev, buf, &need);
    VkDeviceMemory mem = vkAlloc(need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    vkBindBufferMemory(vkDev, buf, mem, 0);
    vkRun([&](VkCommandBuffer cb) {
        vkLayout(cb, im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {uint32_t(w), uint32_t(h), 1};
        vkCmdCopyImageToBuffer(cb, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &c);
        vkLayout(cb, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    });
    std::vector<uint32_t> px(size_t(w) * h);
    void* p = nullptr;
    if (vkMapMemory(vkDev, mem, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS) memcpy(px.data(), p, px.size() * 4);
    return px;
}

ComPtr<ID3D12Device> dev;
ComPtr<ID3D12CommandQueue> queue;
struct Chain {
    std::vector<ComPtr<ID3D12Resource>> images;
    std::vector<VkImage> vkImages;
    uint32_t next = 0;
    int last = -1;  // the image released last
    int w = 0, h = 0;
};
std::map<XrSwapchain, Chain> chains;
uint64_t handles = 0x1000;
int quads = 0, frames = 0, destroyed = 0;
XrCompositionLayerQuad quad{};

XrResult XRAPI_CALL ok() { return XR_SUCCESS; }  // for every call the test doesn't look at
XrResult XRAPI_CALL createSession(XrInstance, const XrSessionCreateInfo*, XrSession* s) {
    *s = (XrSession)handles++;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL formats(XrSession, uint32_t cap, uint32_t* n, int64_t* f) {
    *n = 2;
    if (cap >= 2 && vulkan) f[0] = VK_FORMAT_R16G16B16A16_SFLOAT, f[1] = VK_FORMAT_R8G8B8A8_SRGB;
    else if (cap >= 2) f[0] = DXGI_FORMAT_R10G10B10A2_UNORM, f[1] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL createSwapchain(XrSession, const XrSwapchainCreateInfo* ci, XrSwapchain* out) {
    Chain c;
    c.w = ci->width, c.h = ci->height;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = ci->width, d.Height = ci->height;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;  // as runtimes make them
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (int i = 0; i < 3; i++) {
        if (vulkan) {
            c.vkImages.push_back(vkMakeImage(c.w, c.h));
            continue;
        }
        ComPtr<ID3D12Resource> t;
        const HRESULT hr = dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&t));
        CHECK(SUCCEEDED(hr), "swapchain image: %08lx", hr);
        c.images.push_back(t);
    }
    *out = (XrSwapchain)handles++;
    chains[*out] = c;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL destroySwapchain(XrSwapchain s) {
    for (VkImage im : chains[s].vkImages) vkDeviceWaitIdle(vkDev), vkDestroyImage(vkDev, im, nullptr);
    destroyed += (int)chains.erase(s);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL images(XrSwapchain s, uint32_t cap, uint32_t* n, XrSwapchainImageBaseHeader* out) {
    Chain& c = chains[s];
    *n = 3;
    for (uint32_t i = 0; i < cap && i < *n; i++) {
        if (vulkan) {
            auto& im = reinterpret_cast<XrSwapchainImageVulkanKHR*>(out)[i];
            CHECK(im.type == XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, "image struct type %d", im.type);
            im.image = c.vkImages[i];
            continue;
        }
        auto& im = reinterpret_cast<XrSwapchainImageD3D12KHR*>(out)[i];
        CHECK(im.type == XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR, "image struct type %d", im.type);
        im.texture = c.images[i].Get();
    }
    return XR_SUCCESS;
}
XrResult XRAPI_CALL acquire(XrSwapchain s, const XrSwapchainImageAcquireInfo*, uint32_t* i) {
    Chain& c = chains[s];
    *i = c.next;
    c.next = (c.next + 1) % 3;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL release(XrSwapchain s, const XrSwapchainImageReleaseInfo*) {
    Chain& c = chains[s];
    c.last = (int)(c.next + 2) % 3;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL space(XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* s) {
    *s = (XrSpace)handles++;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL endFrame(XrSession, const XrFrameEndInfo* info) {
    frames++;
    for (uint32_t i = 0; i < info->layerCount; i++)
        if (info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD) quads++, quad = *reinterpret_cast<const XrCompositionLayerQuad*>(info->layers[i]);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL gipa(XrInstance, const char* name, PFN_xrVoidFunction* f) {
    const struct {
        const char* name;
        void* f;
    } table[] = {{"xrCreateSession", (void*)createSession}, {"xrEnumerateSwapchainFormats", (void*)formats},
                 {"xrCreateSwapchain", (void*)createSwapchain}, {"xrDestroySwapchain", (void*)destroySwapchain},
                 {"xrEnumerateSwapchainImages", (void*)images}, {"xrAcquireSwapchainImage", (void*)acquire},
                 {"xrReleaseSwapchainImage", (void*)release}, {"xrCreateReferenceSpace", (void*)space},
                 {"xrEndFrame", (void*)endFrame}};
    *f = (PFN_xrVoidFunction)ok;
    for (auto& t : table)
        if (!strcmp(t.name, name)) *f = (PFN_xrVoidFunction)t.f;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL createInstance(const XrInstanceCreateInfo*, const XrApiLayerCreateInfo*, XrInstance* i) {
    *i = (XrInstance)handles++;
    return XR_SUCCESS;
}

// Waits for the queue, then reads a texture back; it is a render target before and after.
std::vector<uint32_t> readBack(ID3D12Resource* t, int w, int h) {
    const UINT pitch = (w * 4 + 255) & ~255;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = UINT64(pitch) * h;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buf;
    dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buf));
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> cl;
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&cl));
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {t, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = t;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = buf.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, UINT(w), UINT(h), 1, pitch};
    cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cl->ResourceBarrier(1, &b);
    cl->Close();
    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> f;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f));
    queue->Signal(f.Get(), 1);
    f->SetEventOnCompletion(1, nullptr);
    std::vector<uint32_t> px(size_t(w) * h);
    uint8_t* p = nullptr;
    if (SUCCEEDED(buf->Map(0, nullptr, (void**)&p)))
        for (int y = 0; y < h; y++) memcpy(&px[size_t(y) * w], p + size_t(pitch) * y, size_t(w) * 4);
    return px;
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    ComPtr<ID3D12Debug> debug;
    const bool haveDebug = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
    if (haveDebug) debug->EnableDebugLayer();
    ComPtr<IDXGIAdapter> adapter;
    vulkan = argc > 2 && !wcscmp(argv[2], L"vulkan");
    if (vulkan && !vkStart()) return printf("no Vulkan\n"), 2;
    if (argc > 2 && !vulkan) {
        ComPtr<IDXGIFactory4> fac;
        CreateDXGIFactory1(IID_PPV_ARGS(&fac));
        fac->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
    }
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return printf("no Direct3D 12\n"), 2;
    D3D12_COMMAND_QUEUE_DESC qd{};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));

    HMODULE dll = LoadLibraryW(argv[1]);
    auto negotiate = dll ? (PFN_xrNegotiateLoaderApiLayerInterface)GetProcAddress(dll, "xrNegotiateLoaderApiLayerInterface") : nullptr;
    if (!negotiate) return printf("no layer\n"), 2;
    XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION, sizeof(li), 1, 1,
                             XR_MAKE_VERSION(1, 0, 0), XR_MAKE_VERSION(1, 0x3ff, 0xfff)};
    XrNegotiateApiLayerRequest rq{XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST, XR_API_LAYER_INFO_STRUCT_VERSION, sizeof(rq)};
    CHECK(XR_SUCCEEDED(negotiate(&li, "XR_APILAYER_NIR_bitxr", &rq)), "negotiation");
    XrApiLayerNextInfo next{XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO, XR_API_LAYER_NEXT_INFO_STRUCT_VERSION, sizeof(next)};
    strcpy_s(next.layerName, "XR_APILAYER_NIR_bitxr");
    next.nextGetInstanceProcAddr = gipa;
    next.nextCreateApiLayerInstance = createInstance;
    XrApiLayerCreateInfo lc{XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO, XR_API_LAYER_CREATE_INFO_STRUCT_VERSION, sizeof(lc)};
    lc.nextInfo = &next;
    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ici.applicationInfo.applicationName, "Kayak_VR");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    XrInstance inst{};
    CHECK(XR_SUCCEEDED(rq.createApiLayerInstance(&ici, &lc, &inst)), "instance");
    auto get = [&](const char* n) {
        PFN_xrVoidFunction f = nullptr;
        rq.getInstanceProcAddr(inst, n, &f);
        return f;
    };
    XrGraphicsBindingD3D12KHR bind{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR, nullptr, dev.Get(), queue.Get()};
    XrGraphicsBindingVulkanKHR bindVk{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR, nullptr, vkInst, vkPhys, vkDev, vkFamily, 0};
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO, vulkan ? (const void*)&bindVk : &bind};
    XrSession session{};
    CHECK(XR_SUCCEEDED(((PFN_xrCreateSession)get("xrCreateSession"))(inst, &sci, &session)), "session");
    auto end = (PFN_xrEndFrame)get("xrEndFrame");
    CHECK(end != endFrame, "the layer didn't take xrEndFrame");

    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    const XrCompositionLayerBaseHeader* layers[] = {(XrCompositionLayerBaseHeader*)&proj};
    XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO};
    fe.layerCount = 1;
    fe.layers = layers;
    for (int i = 0; i < 300; i++) {  // 3 s: several pictures, so every slot and image is used again
        fe.displayTime = 1 + i;
        end(session, &fe);
        Sleep(10);
    }
    CHECK(frames == 300, "%d frames reached the runtime", frames);
    CHECK(quads > 200, "the overlay was in %d of 300 frames", quads);
    if (quads) {
        Chain& c = chains[quad.subImage.swapchain];
        CHECK(c.last >= 0, "no image released");
        if (c.last >= 0) {
            const auto px = vulkan ? vkReadBack(c.vkImages[c.last], c.w, c.h) : readBack(c.images[c.last].Get(), c.w, c.h);
            size_t board = 0, bright = 0;
            for (uint32_t p : px) board += (p >> 24) > 150, bright += (p >> 24) > 250 && (p & 255) > 150;
            printf("overlay %dx%d: %.0f%% covered, %zu bright pixels, corner %08x\n", c.w, c.h, 100.0 * board / px.size(), bright, px[0]);
            CHECK(board > px.size() / 4 && bright > 500, "the picture isn't in the image");
            CHECK(px[0] == 0, "the corner isn't clear");
            FILE* f = nullptr;
            char out[MAX_PATH];
            if (GetEnvironmentVariableA("BITXR_OVERLAY_OUT", out, MAX_PATH) && !fopen_s(&f, out, "wb") && f) {
                fwrite(px.data(), 4, px.size(), f);
                fclose(f);
            }
        }
    }
    ((PFN_xrDestroySession)get("xrDestroySession"))(session);
    CHECK(destroyed >= 1 && chains.empty(), "the overlay's swapchain wasn't destroyed");
    ((PFN_xrDestroyInstance)get("xrDestroyInstance"))(inst);
    ComPtr<ID3D12InfoQueue> iq;
    if (haveDebug && SUCCEEDED(dev.As(&iq))) {
        const UINT64 n = iq->GetNumStoredMessages();
        for (UINT64 i = 0; i < n; i++) {
            SIZE_T len = 0;
            iq->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* m = (D3D12_MESSAGE*)buf.data();
            if (FAILED(iq->GetMessage(i, m, &len))) continue;
            CHECK(m->Severity > D3D12_MESSAGE_SEVERITY_WARNING, "Direct3D: %s", m->pDescription);
        }
    }
    printf("Direct3D debug layer %s; %s\n", haveDebug ? "on" : "not installed", failures ? "FAILED" : "ALL CHECKS PASSED");
    return failures ? 1 : 0;
}
