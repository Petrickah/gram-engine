#include "Gram/Renderer/Common.hpp"
#include "Gram/Renderer/VulkanAccelerationStructure.hpp"

#ifdef GRAM_VULKAN_RENDERER
GRAM_NAMESPACE_BEGIN

VulkanAccelerationStructure VulkanAccelerationStructure::Create(VulkanDevice& device, vk::AccelerationStructureTypeKHR type, vk::DeviceSize size)
{
    VulkanAccelerationStructure result;
    GramCheck_(device.HasRayQuery(), return result, "VulkanAccelerationStructure::Create: the device has no ray queries");
    GramCheck_(size > 0, return result, "VulkanAccelerationStructure::Create: an empty acceleration structure");

    result.m_Buffer = VulkanBuffer::Create(device, size, vk::MemoryPropertyFlagBits::eDeviceLocal, vkAccelerationStructureStorageUsage);
    GramCheck_(result.m_Buffer.IsValid(), return VulkanAccelerationStructure(), "VulkanAccelerationStructure::Create: its buffer couldn't be made");

    const vk::Device logicalDevice = static_cast<vk::Device>(device.GetLogicalDevice());
    const vk::AccelerationStructureCreateInfoKHR info {
        .buffer = result.m_Buffer.Get(),
        .offset = 0,
        .size   = size,
        .type   = type,
    };
    vk::AccelerationStructureKHR handle;
    GramVulkanCheck_(logicalDevice.createAccelerationStructureKHR(&info, nullptr, &handle, device.GetDispatch()),
                     "error creating the acceleration structure", return VulkanAccelerationStructure());

    result.m_Handle   = handle;
    result.m_Type     = type;
    result.m_Device   = logicalDevice;
    result.m_Dispatch = &device.GetDispatch();
    result.m_Address  = logicalDevice.getAccelerationStructureAddressKHR(vk::AccelerationStructureDeviceAddressInfoKHR { .accelerationStructure = handle }, device.GetDispatch());
    return result;
}

VulkanAccelerationStructure& VulkanAccelerationStructure::operator=(VulkanAccelerationStructure&& other) noexcept
{
    if (this == &other) return *this;
    Destroy();
    m_Buffer   = std::move(other.m_Buffer);
    m_Handle   = std::exchange(other.m_Handle, vk::AccelerationStructureKHR {});
    m_Type     = other.m_Type;
    m_Address  = std::exchange(other.m_Address, 0);
    m_Device   = other.m_Device;
    m_Dispatch = other.m_Dispatch;
    return *this;
}

// Before its buffer goes (the member's own destructor, after this): the structure lives in that memory.
void VulkanAccelerationStructure::Destroy()
{
    if (m_Handle && m_Device && m_Dispatch) m_Device.destroyAccelerationStructureKHR(m_Handle, nullptr, *m_Dispatch);
    m_Handle  = vk::AccelerationStructureKHR {};
    m_Address = 0;
}

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_VULKAN_RENDERER
