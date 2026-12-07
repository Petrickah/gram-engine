#include "Gram/Renderer/Common.hpp"
#include "Gram/Renderer/VulkanBuffer.hpp"

#ifdef GRAM_PLATFORM_WINDOWS
    #ifndef NOMINMAX
    #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    // vulkan.hpp is included without VK_USE_PLATFORM_WIN32_KHR (it would pull <windows.h> into every file): the
    // Win32 part of the C API, for this file only.
    #include <vulkan/vulkan_win32.h>
#endif // #ifdef GRAM_PLATFORM_WINDOWS

#ifdef GRAM_PLATFORM_APPLE
    // The Metal part of the C API (plain C++ here: MTLBuffer_id is a void*), for this file only.
    #include <vulkan/vulkan_metal.h>
#endif // #ifdef GRAM_PLATFORM_APPLE

#ifdef GRAM_VULKAN_RENDERER
GRAM_NAMESPACE_BEGIN

VulkanBuffer VulkanBuffer::Create(VulkanDevice &device, vk::DeviceSize size, vk::MemoryPropertyFlags properties, vk::BufferUsageFlags usage)
{
    vk::BufferCreateInfo bufferInfo {
        .size        = size,
        .usage       = usage,
        .sharingMode = vk::SharingMode::eExclusive
    };

    vk::Device logicalDevice = static_cast<vk::Device>(device.GetLogicalDevice());

    auto buffer = logicalDevice.createBufferUnique(bufferInfo);
    GramVulkanCheck_(buffer.result, "error creating the buffer", return VulkanBuffer());

    vk::MemoryRequirements memRequirements = logicalDevice.getBufferMemoryRequirements(*buffer.value);
    auto memoryType = device.FindMemoryType(memRequirements.memoryTypeBits, properties);
    GramCheck_(memoryType.has_value(), return VulkanBuffer(), "error reading the memory type");

    // A buffer the GPU reaches by address (acceleration structures, their inputs and scratch, a shader binding table)
    // needs memory allocated for it: bufferDeviceAddress is only enabled with ray queries.
    const bool addressed = static_cast<bool>(usage & vk::BufferUsageFlagBits::eShaderDeviceAddress);
    GramCheck_(!addressed || device.HasRayQuery(), return VulkanBuffer(), "VulkanBuffer::Create: a device address needs ray queries (bufferDeviceAddress)");
    const vk::MemoryAllocateFlagsInfo addressInfo { .flags = vk::MemoryAllocateFlagBits::eDeviceAddress };

    vk::MemoryAllocateInfo memoryAllocateInfo {
        .pNext           = addressed ? &addressInfo : nullptr,
        .allocationSize  = memRequirements.size,
        .memoryTypeIndex = *memoryType
    };

    auto memory = logicalDevice.allocateMemoryUnique(memoryAllocateInfo);
    GramVulkanCheck_(memory.result, "error allocating the buffer memory", return VulkanBuffer());
    GramVulkanCheck_(logicalDevice.bindBufferMemory(*buffer.value, *memory.value, 0), "error binding the buffer memory", return VulkanBuffer());

    return VulkanBuffer(device, size, std::move(buffer.value), std::move(memory.value), properties, usage, memRequirements.size);
}

vk::DeviceAddress VulkanBuffer::GetDeviceAddress() const
{
    if (!IsValid() || !(m_Usage & vk::BufferUsageFlagBits::eShaderDeviceAddress)) return 0;
    return m_Device.getBufferAddress(vk::BufferDeviceAddressInfo { .buffer = *m_Buffer });
}

#ifdef GRAM_VULKAN_EXTERNAL_MEMORY
VulkanBuffer VulkanBuffer::CreateExported(VulkanDevice& device, vk::DeviceSize size, vk::BufferUsageFlags usage)
{
    GramCheck_(device.IsExtensionEnabled(vkExternalMemoryExtension), return VulkanBuffer(), "VulkanBuffer::CreateExported: {} isn't enabled", vkExternalMemoryExtension);

#ifdef GRAM_PLATFORM_WINDOWS
    constexpr vk::ExternalMemoryHandleTypeFlags handleType = vk::ExternalMemoryHandleTypeFlagBits::eOpaqueWin32;
#else
    // vulkan.hpp names it eMtlbufferEXT only with VK_USE_PLATFORM_METAL_EXT: the C value.
    constexpr vk::ExternalMemoryHandleTypeFlags handleType = static_cast<vk::ExternalMemoryHandleTypeFlagBits>(VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLBUFFER_BIT_EXT);
#endif
    vk::Device logicalDevice = static_cast<vk::Device>(device.GetLogicalDevice());

    // The buffer declares the handle type it will be exported with, before its memory requirements are asked.
    const vk::ExternalMemoryBufferCreateInfo externalInfo { .handleTypes = handleType };
    const vk::BufferCreateInfo bufferInfo {
        .pNext       = &externalInfo,
        .size        = size,
        .usage       = usage,
        .sharingMode = vk::SharingMode::eExclusive
    };
    auto buffer = logicalDevice.createBufferUnique(bufferInfo);
    GramVulkanCheck_(buffer.result, "error creating the exported buffer", return VulkanBuffer());

    const vk::MemoryRequirements requirements = logicalDevice.getBufferMemoryRequirements(*buffer.value);
    const vk::MemoryPropertyFlags properties  = vk::MemoryPropertyFlagBits::eDeviceLocal;
    auto memoryType = device.FindMemoryType(requirements.memoryTypeBits, properties);
    GramCheck_(memoryType.has_value(), return VulkanBuffer(), "error reading the exported buffer's memory type");

    // Dedicated: the memory holds this buffer alone, which the importer is told (OIDN's Dedicated flag, CUDA's
    // cudaExternalMemoryDedicated) and which NVIDIA's driver prefers for exported memory.
    const vk::MemoryDedicatedAllocateInfo dedicatedInfo { .buffer = *buffer.value };
    const vk::ExportMemoryAllocateInfo    exportInfo    { .pNext = &dedicatedInfo, .handleTypes = handleType };
    const vk::MemoryAllocateInfo          allocateInfo  {
        .pNext           = &exportInfo,
        .allocationSize  = requirements.size,
        .memoryTypeIndex = *memoryType
    };
    auto memory = logicalDevice.allocateMemoryUnique(allocateInfo);
    GramVulkanCheck_(memory.result, "error allocating the exported buffer's memory", return VulkanBuffer());
    GramVulkanCheck_(logicalDevice.bindBufferMemory(*buffer.value, *memory.value, 0), "error binding the exported buffer's memory", return VulkanBuffer());

    return VulkanBuffer(device, size, std::move(buffer.value), std::move(memory.value), properties, usage, requirements.size);
}
#endif // #ifdef GRAM_VULKAN_EXTERNAL_MEMORY

#ifdef GRAM_PLATFORM_WINDOWS
std::shared_ptr<void> VulkanBuffer::ExportWin32Handle() const
{
    if (!IsValid()) return nullptr;

    // An extension function: the loader doesn't export it, so it's looked up on the device.
    const auto getHandle = reinterpret_cast<PFN_vkGetMemoryWin32HandleKHR>(vkGetDeviceProcAddr(static_cast<VkDevice>(m_Device), "vkGetMemoryWin32HandleKHR"));
    GramCheck_(getHandle != nullptr, return nullptr, "VulkanBuffer::ExportWin32Handle: vkGetMemoryWin32HandleKHR not found (is VK_KHR_external_memory_win32 enabled?)");

    const VkMemoryGetWin32HandleInfoKHR info {
        .sType      = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,
        .memory     = static_cast<VkDeviceMemory>(*m_Memory),
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
    };
    HANDLE handle = nullptr;
    GramVulkanCheck_(static_cast<vk::Result>(getHandle(static_cast<VkDevice>(m_Device), &info, &handle)), "error exporting the buffer's memory", return nullptr);

    // An opaque Win32 handle is a real NT handle: the exporter owns it and closes it.
    return std::shared_ptr<void>(handle, [](void* h) { if (h) CloseHandle(h); });
}
#endif // #ifdef GRAM_PLATFORM_WINDOWS

#ifdef GRAM_PLATFORM_APPLE
void* VulkanBuffer::ExportMetalBuffer() const
{
    if (!IsValid()) return nullptr;

    const auto getHandle = reinterpret_cast<PFN_vkGetMemoryMetalHandleEXT>(vkGetDeviceProcAddr(static_cast<VkDevice>(m_Device), "vkGetMemoryMetalHandleEXT"));
    GramCheck_(getHandle != nullptr, return nullptr, "VulkanBuffer::ExportMetalBuffer: vkGetMemoryMetalHandleEXT not found (is VK_EXT_external_memory_metal enabled?)");

    const VkMemoryGetMetalHandleInfoEXT info {
        .sType      = VK_STRUCTURE_TYPE_MEMORY_GET_METAL_HANDLE_INFO_EXT,
        .memory     = static_cast<VkDeviceMemory>(*m_Memory),
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLBUFFER_BIT_EXT,
    };
    void* handle = nullptr;
    GramVulkanCheck_(static_cast<vk::Result>(getHandle(static_cast<VkDevice>(m_Device), &info, &handle)), "error exporting the buffer's MTLBuffer", return nullptr);
    return handle;
}
#endif // #ifdef GRAM_PLATFORM_APPLE

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_VULKAN_RENDERER
