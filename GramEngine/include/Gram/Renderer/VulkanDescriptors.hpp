#pragma once

#include "Gram/Renderer/VulkanBuffer.hpp"
#include "Gram/Renderer/VulkanDevice.hpp"
#include "Gram/Renderer/VulkanImage.hpp"

#include <cstdint>

#ifdef GRAM_VULKAN_RENDERER
GRAM_NAMESPACE_BEGIN

class VulkanDescriptors : private MoveObject
{
public:
    static VulkanDescriptors Create(VulkanDevice& device, uint32_t setCount, std::span<const vk::DescriptorSetLayoutBinding> bindings, std::span<const vk::DescriptorBindingFlags> flags = {}, uint32_t variableCount = 0)
    {
        std::vector<vk::DescriptorPoolSize> poolSizes;
        std::for_each(bindings.begin(), bindings.end(), [&poolSizes, setCount](const vk::DescriptorSetLayoutBinding& binding)
        {
            poolSizes.push_back({
                .type            = binding.descriptorType,
                .descriptorCount = binding.descriptorCount * setCount
            });
        });

        auto logicalDevice  = static_cast<vk::Device>(device.GetLogicalDevice());
        auto descriptorPool = logicalDevice.createDescriptorPoolUnique({
            .flags         = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets       = setCount,
            .poolSizeCount = static_cast<uint32_t>(poolSizes.size()),
            .pPoolSizes    = poolSizes.data()
        });
        GramVulkanCheck_(descriptorPool.result, "error creating the descriptor pool", return VulkanDescriptors());

        const vk::DescriptorSetLayoutBindingFlagsCreateInfo bindingFlags
        {
            .bindingCount  = static_cast<uint32_t>(flags.size()),
            .pBindingFlags = flags.data(),
        };

        auto descriptorLayout = logicalDevice.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo
        {
            .pNext        = flags.empty() ? nullptr : &bindingFlags,
            .bindingCount = static_cast<uint32_t>(bindings.size()),
            .pBindings    = bindings.data(),
        });

        GramVulkanCheck_(descriptorLayout.result, "error creating the descriptor layout", return VulkanDescriptors());

        const std::vector<uint32_t> counts(setCount, variableCount);
        const std::vector<vk::DescriptorSetLayout> layouts(setCount, *descriptorLayout.value);
        const vk::DescriptorSetVariableDescriptorCountAllocateInfo variable
        {
            .descriptorSetCount = setCount,
            .pDescriptorCounts  = counts.data(),
        };
        auto descriptorSets = logicalDevice.allocateDescriptorSetsUnique(vk::DescriptorSetAllocateInfo 
        {
            .pNext              = flags.empty() ? nullptr : &variable,
            .descriptorPool     = *descriptorPool.value,
            .descriptorSetCount = static_cast<uint32_t>(layouts.size()),
            .pSetLayouts        = layouts.data(),
        });
        
        GramVulkanCheck_(descriptorSets.result, "error creating the descriptor set", return VulkanDescriptors());
        return VulkanDescriptors(std::move(descriptorLayout.value), std::move(descriptorPool.value), std::move(descriptorSets.value), bindings);
    }

    void Write(VulkanDevice& device, uint32_t binding, std::span<const VulkanBuffer> perFrame, vk::DeviceSize range)
    {
        auto logicalDevice = static_cast<vk::Device>(device.GetLogicalDevice());
        for (uint32_t frameIndex = 0; frameIndex < perFrame.size(); frameIndex++)
        {
            vk::DescriptorBufferInfo bufferInfo
            {
                .buffer = perFrame[frameIndex].Get(),
                .offset = 0,
                .range  = range
            };

            logicalDevice.updateDescriptorSets(vk::WriteDescriptorSet
            {
                .dstSet          = Get(frameIndex),
                .dstBinding      = binding,
                .descriptorCount = 1,
                .descriptorType  = GetType(binding),
                .pBufferInfo     = &bufferInfo
            }, {});
        }
    }

    // One buffer for every set: one nothing writes after its creation, so every frame in flight reads the same.
    void Write(VulkanDevice& device, uint32_t binding, const VulkanBuffer& buffer, vk::DeviceSize range)
    {
        auto logicalDevice = static_cast<vk::Device>(device.GetLogicalDevice());
        for (uint32_t frameIndex = 0; frameIndex < m_Sets.size(); frameIndex++)
        {
            vk::DescriptorBufferInfo bufferInfo { .buffer = buffer.Get(), .offset = 0, .range = range };
            logicalDevice.updateDescriptorSets(vk::WriteDescriptorSet
            {
                .dstSet          = Get(frameIndex),
                .dstBinding      = binding,
                .descriptorCount = 1,
                .descriptorType  = GetType(binding),
                .pBufferInfo     = &bufferInfo
            }, {});
        }
    }

    // A sampler alone (vk::DescriptorType::eSampler): only .sampler in the image info.
    void Write(VulkanDevice& device, uint32_t binding, vk::Sampler sampler)
    {
        // like the image Write: a vk::DescriptorImageInfo { .sampler = sampler }, one updateDescriptorSets per set
        auto logicalDevice = static_cast<vk::Device>(device.GetLogicalDevice());
        vk::DescriptorImageInfo imageInfo
        {
            .sampler = sampler,
        };

        for (uint32_t setIndex = 0; setIndex < m_Sets.size(); setIndex++)
        {
            logicalDevice.updateDescriptorSets(vk::WriteDescriptorSet {
                .dstSet          = *m_Sets[setIndex],
                .dstBinding      = binding,
                .descriptorCount = 1,
                .descriptorType  = GetType(binding),
                .pImageInfo      = &imageInfo
            }, {});
        }
    }

    // A bindless array: element i = images[i]. An invalid image is skipped: a hole, which ePartiallyBound allows.
    void Write(VulkanDevice& device, uint32_t binding, std::span<const VulkanImage> images)
    {
        // for each set, for each valid image i:
        //   vk::DescriptorImageInfo { .imageView = images[i].GetView(), .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal }
        //   WriteDescriptorSet { .dstSet, .dstBinding = binding, .dstArrayElement = i, .descriptorCount = 1, .descriptorType, .pImageInfo }
        auto logicalDevice = static_cast<vk::Device>(device.GetLogicalDevice());

        std::vector<vk::DescriptorImageInfo> infos;
        std::vector<vk::WriteDescriptorSet>  writes;
        infos.reserve(images.size());   // no reallocation: the writes keep pointers into it

        for (uint32_t imageIndex = 0; imageIndex < images.size(); imageIndex++)
        {
            if (!images[imageIndex].IsValid()) continue;
            
            infos.push_back(vk::DescriptorImageInfo
            {
                .imageView = images[imageIndex].GetView(),
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal
            });
            
            writes.push_back(vk::WriteDescriptorSet {
                /* .dstSet       = *m_Sets[setIndex] // written at updateDescriptorSets call */ 
                .dstBinding      = binding,
                .dstArrayElement = imageIndex,
                .descriptorCount = 1,
                .descriptorType  = GetType(binding),
                .pImageInfo      = &infos.back()
            });
        }

        for (uint32_t setIndex = 0; setIndex < m_Sets.size(); setIndex++)
        {
            for (vk::WriteDescriptorSet& write : writes)
            {
                write.dstSet = *m_Sets[setIndex];
            }

            logicalDevice.updateDescriptorSets(writes, {});
        }
    }

    void Write(VulkanDevice& device, uint32_t binding, const VulkanImage& image, vk::ImageLayout layout = vk::ImageLayout::eShaderReadOnlyOptimal)
    {
        auto logicalDevice = static_cast<vk::Device>(device.GetLogicalDevice());
        vk::DescriptorImageInfo imageInfo
        {
            .sampler     = image.GetSampler(),
            .imageView   = image.GetView(),
            .imageLayout = layout
        };

        for (uint32_t setIndex = 0; setIndex < m_Sets.size(); setIndex++)
        {
            logicalDevice.updateDescriptorSets(vk::WriteDescriptorSet {
                .dstSet          = *m_Sets[setIndex],
                .dstBinding      = binding,
                .descriptorCount = 1,
                .descriptorType  = GetType(binding),
                .pImageInfo      = &imageInfo
            }, {});
        }
    }

    // A TLAS, in every set: the handle goes through a chained WriteDescriptorSetAccelerationStructureKHR, not an
    // image or buffer info (descriptorCount still counts the structures). Only while no frame in flight uses the sets.
    void Write(VulkanDevice& device, uint32_t binding, vk::AccelerationStructureKHR structure)
    {
        auto logicalDevice = static_cast<vk::Device>(device.GetLogicalDevice());
        for (uint32_t setIndex = 0; setIndex < m_Sets.size(); setIndex++)
        {
            const vk::WriteDescriptorSetAccelerationStructureKHR structureInfo
            {
                .accelerationStructureCount = 1,
                .pAccelerationStructures    = &structure,
            };

            logicalDevice.updateDescriptorSets(vk::WriteDescriptorSet {
                .pNext           = &structureInfo,
                .dstSet          = *m_Sets[setIndex],
                .dstBinding      = binding,
                .descriptorCount = 1,
                .descriptorType  = GetType(binding),
            }, {});
        }
    }

    vk::DescriptorSetLayout GetLayout()               const { return *m_Layout;                           }
    vk::DescriptorSet       Get(uint32_t frameIndex)  const { return *m_Sets[frameIndex];                 }
    vk::DescriptorType      GetType(uint32_t binding) const
    {
        auto it = std::ranges::find(m_Bindings, binding, &vk::DescriptorSetLayoutBinding::binding);
        return it != m_Bindings.end() ? it->descriptorType : vk::DescriptorType{};
    }

private:
    VulkanDescriptors() = default;
    VulkanDescriptors(vk::UniqueDescriptorSetLayout layout, vk::UniqueDescriptorPool pool, std::vector<vk::UniqueDescriptorSet> sets, std::span<const vk::DescriptorSetLayoutBinding> bindings)
        : m_Layout(std::move(layout))
        , m_Pool(std::move(pool))
        , m_Sets(std::move(sets))
        , m_Bindings(bindings.begin(), bindings.end())
    {}

private:
    vk::UniqueDescriptorSetLayout               m_Layout;
    vk::UniqueDescriptorPool                    m_Pool;
    std::vector<vk::UniqueDescriptorSet>        m_Sets;
    std::vector<vk::DescriptorSetLayoutBinding> m_Bindings;
};

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_VULKAN_RENDERER