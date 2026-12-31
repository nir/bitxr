#pragma once
// Copies a picture into a Vulkan image, on the queue the app gave to OpenXR: for the
// overlay (head_quad.h) in Vulkan apps. The app's own Vulkan is used, nothing is linked.

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <cstdint>

namespace bitxr {

struct VulkanGpu {
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;  // null: not usable
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkPhysicalDeviceMemoryProperties memory{};

    // From the app's XrGraphicsBindingVulkanKHR. False if a function is missing.
    bool open(VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice dev, uint32_t queueFamily, uint32_t queueIndex);

#define BITXR_VK_DEVICE(X)                                                                                       \
    X(GetDeviceQueue) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) \
    X(EndCommandBuffer) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory)        \
    X(FreeMemory) X(BindBufferMemory) X(MapMemory) X(CreateFence) X(DestroyFence) X(ResetFences)                 \
    X(GetFenceStatus) X(WaitForFences) X(CmdPipelineBarrier) X(CmdCopyBufferToImage) X(QueueSubmit)
#define BITXR_VK_MEMBER(f) PFN_vk##f f = nullptr;
    BITXR_VK_DEVICE(BITXR_VK_MEMBER)
#undef BITXR_VK_MEMBER
};

// Render thread, inside the app's xrEndFrame: there OpenXR lets a layer or runtime use the queue.
// close() must come before the app's device goes, so there is no destructor that does it.
class VulkanCopy {
public:
    bool ready(const VulkanGpu& gpu) const;  // a slot is free
    // dst is, and stays, in the colour attachment layout, as OpenXR has its swapchain images.
    // Never waits for the GPU.
    bool write(const VulkanGpu& gpu, VkImage dst, const uint32_t* px, int w, int h);
    void close();  // waits for the GPU, for half a second at most

private:
    struct Slot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* mapped = nullptr;
        bool used = false;  // submitted at least once since the fence was made
    };
    bool make(Slot& s, VkDeviceSize size);
    VulkanGpu m_gpu;
    VkCommandPool m_pool = VK_NULL_HANDLE;
    VkDeviceSize m_size = 0;
    Slot m_slots[3];
};

}  // namespace bitxr
