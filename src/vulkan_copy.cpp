#include "vulkan_copy.h"

#include <windows.h>

#include <cstring>

#include "log.h"

namespace bitxr {

bool VulkanGpu::open(VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice dev, uint32_t queueFamily,
                     uint32_t queueIndex) {
    device = VK_NULL_HANDLE;
    const HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");  // the app has it loaded
    auto instanceProc = loader ? (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(loader, "vkGetInstanceProcAddr") : nullptr;
    if (!instanceProc || !instance || !physicalDevice || !dev) return false;
    auto deviceProc = (PFN_vkGetDeviceProcAddr)instanceProc(instance, "vkGetDeviceProcAddr");
    auto memoryProps = (PFN_vkGetPhysicalDeviceMemoryProperties)instanceProc(instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!deviceProc || !memoryProps) return false;
    bool ok = true;
#define BITXR_VK_LOAD(f)                          \
    f = (PFN_vk##f)deviceProc(dev, "vk" #f); \
    ok = ok && f;
    BITXR_VK_DEVICE(BITXR_VK_LOAD)
#undef BITXR_VK_LOAD
    if (!ok) return false;
    GetDeviceQueue(dev, queueFamily, queueIndex, &queue);
    if (!queue) return false;
    memoryProps(physicalDevice, &memory);
    physical = physicalDevice;
    family = queueFamily;
    device = dev;
    return true;
}

bool VulkanCopy::ready(const VulkanGpu& gpu) const {
    for (const Slot& s : m_slots)
        if (!s.used || gpu.GetFenceStatus(gpu.device, s.fence) == VK_SUCCESS) return true;
    return false;
}

bool VulkanCopy::make(Slot& s, VkDeviceSize size) {
    const VulkanGpu& v = m_gpu;
    if (!m_pool) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = v.family;
        if (v.CreateCommandPool(v.device, &pi, nullptr, &m_pool) != VK_SUCCESS) return false;
    }
    if (!s.cmd) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = m_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (v.AllocateCommandBuffers(v.device, &ai, &s.cmd) != VK_SUCCESS) return false;
    }
    if (!s.fence) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (v.CreateFence(v.device, &fi, nullptr, &s.fence) != VK_SUCCESS) return false;
    }
    if (!s.buffer) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = size;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (v.CreateBuffer(v.device, &bi, nullptr, &s.buffer) != VK_SUCCESS) return false;
    }
    if (!s.mapped) {
        VkMemoryRequirements need{};
        v.GetBufferMemoryRequirements(v.device, s.buffer, &need);
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = 0;
        while (type < v.memory.memoryTypeCount &&
               (!(need.memoryTypeBits >> type & 1) || (v.memory.memoryTypes[type].propertyFlags & want) != want))
            type++;
        VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mi.allocationSize = need.size;
        mi.memoryTypeIndex = type;
        if (type == v.memory.memoryTypeCount || s.mem || v.AllocateMemory(v.device, &mi, nullptr, &s.mem) != VK_SUCCESS)
            return false;
        if (v.BindBufferMemory(v.device, s.buffer, s.mem, 0) != VK_SUCCESS ||
            v.MapMemory(v.device, s.mem, 0, VK_WHOLE_SIZE, 0, &s.mapped) != VK_SUCCESS) {
            s.mapped = nullptr;
            return false;
        }
    }
    return true;
}

bool VulkanCopy::write(const VulkanGpu& gpu, VkImage dst, const uint32_t* px, int w, int h) {
    const VkDeviceSize size = VkDeviceSize(w) * h * 4;
    if (m_gpu.device != gpu.device || m_size != size) {
        close();
        m_gpu = gpu;
        m_size = size;
    }
    Slot* s = nullptr;
    for (Slot& each : m_slots)
        if (!s && (!each.used || gpu.GetFenceStatus(gpu.device, each.fence) == VK_SUCCESS)) s = &each;
    if (!s || !make(*s, size)) return false;
    if (s->used && gpu.ResetFences(gpu.device, 1, &s->fence) != VK_SUCCESS) return false;
    s->used = false;
    memcpy(s->mapped, px, (size_t)size);

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (gpu.BeginCommandBuffer(s->cmd, &bi) != VK_SUCCESS) return false;  // also resets it
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = dst;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    gpu.CmdPipelineBarrier(s->cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {uint32_t(w), uint32_t(h), 1};
    gpu.CmdCopyBufferToImage(s->cmd, s->buffer, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    gpu.CmdPipelineBarrier(s->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &b);
    if (gpu.EndCommandBuffer(s->cmd) != VK_SUCCESS) return false;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s->cmd;
    if (gpu.QueueSubmit(gpu.queue, 1, &si, s->fence) != VK_SUCCESS) return false;
    s->used = true;
    return true;
}

void VulkanCopy::close() {
    const VulkanGpu& v = m_gpu;
    if (v.device) {
        bool busy = false;
        for (Slot& s : m_slots)
            if (s.used) busy |= v.WaitForFences(v.device, 1, &s.fence, VK_TRUE, 500'000'000) == VK_TIMEOUT;
        if (busy) {
            logf("overlay: the GPU is still busy with its picture; its memory is left as it is");
        } else {
            for (Slot& s : m_slots) {
                if (s.buffer) v.DestroyBuffer(v.device, s.buffer, nullptr);
                if (s.mem) v.FreeMemory(v.device, s.mem, nullptr);
                if (s.fence) v.DestroyFence(v.device, s.fence, nullptr);
            }
            if (m_pool) v.DestroyCommandPool(v.device, m_pool, nullptr);  // and its command buffers
        }
    }
    for (Slot& s : m_slots) s = {};
    m_pool = VK_NULL_HANDLE;
    m_size = 0;
    m_gpu = {};
}

}  // namespace bitxr
