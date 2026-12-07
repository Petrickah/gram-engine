#pragma once

#include "Gram/Renderer/VulkanBuffer.hpp"

#ifdef GRAM_VULKAN_RENDERER
GRAM_NAMESPACE_BEGIN

// An acceleration structure and the device-local buffer it lives in (Task 5.5): a BLAS over one geometry's triangles
// or boxes, or a TLAS over instances of them. Only the object: what goes into it, its build (sizes, scratch,
// vkCmdBuildAccelerationStructuresKHR) and its updates are the caller's. Destroyed with it; move-only.
//
// Only on a device with ray queries (VulkanDevice::HasRayQuery); invalid otherwise.
class VulkanAccelerationStructure : public MoveObject
{
public:
    // Room for `size` bytes: the build sizes' accelerationStructureSize.
    static VulkanAccelerationStructure Create(VulkanDevice& device, vk::AccelerationStructureTypeKHR type, vk::DeviceSize size);

    VulkanAccelerationStructure() = default;
    ~VulkanAccelerationStructure() { Destroy(); }
    VulkanAccelerationStructure(VulkanAccelerationStructure&& other) noexcept { *this = std::move(other); }
    VulkanAccelerationStructure& operator=(VulkanAccelerationStructure&& other) noexcept;

    bool                              IsValid()          const { return static_cast<bool>(m_Handle); }
    vk::AccelerationStructureKHR      Get()              const { return m_Handle; }
    vk::AccelerationStructureTypeKHR  GetType()          const { return m_Type; }
    vk::DeviceSize                    GetSize()          const { return m_Buffer.GetSize(); }
    // What a TLAS instance points at (its BLAS), and what a descriptor or a build's destination is given.
    vk::DeviceAddress                 GetDeviceAddress() const { return m_Address; }

private:
    void Destroy();

    VulkanBuffer                             m_Buffer;
    vk::AccelerationStructureKHR             m_Handle   = {};
    vk::AccelerationStructureTypeKHR         m_Type     = vk::AccelerationStructureTypeKHR::eBottomLevel;
    vk::DeviceAddress                        m_Address  = 0;
    vk::Device                               m_Device   = {};
    const vk::detail::DispatchLoaderDynamic* m_Dispatch = nullptr;
};

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_VULKAN_RENDERER
