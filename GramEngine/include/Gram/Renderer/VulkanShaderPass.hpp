#pragma once

#include "Gram/Logging/GramLogger.hpp"
#include "Gram/Renderer/Common.hpp"
#include "Gram/Renderer/PassLayout.hpp"
#include "Gram/Renderer/VulkanAccelerationStructure.hpp"
#include "Gram/Renderer/VulkanBuffer.hpp"
#include "Gram/Renderer/VulkanDescriptors.hpp"
#include "Gram/Renderer/VulkanPass.hpp"
#include "Gram/Renderer/VulkanPipeline.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"

#include <optional>

#ifdef GRAM_VULKAN_RENDERER
GRAM_NAMESPACE_BEGIN

template <typename Params>
class VulkanShaderPass : public VulkanPass
{
private:
    template <typename T> static inline constexpr char ElementTag = 0;

    struct ImageSlot
    {
        std::shared_ptr<VulkanRenderTarget> Target;                     // a target that may be recreated (resized)
        const VulkanImage*                  Fixed      = nullptr;       // or an image that never changes (the skybox)
        std::optional<uint64_t>             Generation = std::nullopt;  // what the descriptor points at now; empty = never written
    };

    struct BufferSlot
    {
        std::array<VulkanBuffer, vkMaxFramesInFlight> PerFrame;                // one per frame in flight, like the uniform
        VulkanBuffer                                  Static;                  // or one device-local buffer, written once
        uint32_t                                      Capacity    = 0;         // elements
        const void*                                   ElementType = nullptr;   // the element type it was created for
        std::array<std::optional<uint64_t>, vkMaxFramesInFlight> Versions {};   // per frame in flight: what its copy holds (Upload's version); none yet
    };

public:
    using ParamsType = Params;   // the generated uniform and bindings this pass was made from
    // outputFormat: what a Raster pass draws into; a Compute pass ignores it. A RayTracing pass gets no pipeline here:
    // its shader groups are its own (the derived pass makes it from GetSetLayouts and assigns m_Pipeline), as its
    // shader binding table and its traceRaysKHR in OnRecord are.
    VulkanShaderPass(VulkanDevice& device, const VulkanShader& shader, vk::Format outputFormat = vk::Format::eUndefined)
        : m_Descriptors(VulkanDescriptors::Create(device, Gram::vkMaxFramesInFlight, LayoutBindings(device, 0)))
        , m_ImageDescriptors(VulkanDescriptors::Create(device, Gram::vkMaxFramesInFlight, LayoutBindings(device, 1)))
        , m_Pipeline(CreatePipeline(device, shader, outputFormat, std::array { m_Descriptors.GetLayout(), m_ImageDescriptors.GetLayout() }))
    {
        if constexpr (HasUniform)
        {
            m_Uniforms = VulkanBuffer::Create<UniformBuffer<Params>>(device);
            m_Descriptors.Write(device, Params::UniformBinding, m_Uniforms, sizeof(Params));
        }

        if constexpr (HasTextures)
        {
            m_TextureDescriptors.emplace(VulkanDescriptors::Create(device, Gram::vkMaxFramesInFlight, LayoutBindings(device, 2), TextureFlags, MaxTextures));
        }
    }

    const char* GetName() const override { return Params::Shader; }
    bool IsValid() const { return m_Pipeline.IsValid(); }

    void SetImage(uint32_t binding, std::shared_ptr<VulkanRenderTarget> target)
    {
        m_Images[binding].Target = target;
    }

    void SetImage(uint32_t binding, const VulkanImage& image)
    {
        m_Images[binding].Fixed      = &image;
        m_Images[binding].Generation = std::nullopt;   // written by the next Record: the image may have been replaced in place
    }

    // A set 0 binding pointed at buffers someone else owns and fills (a scene two passes draw): one per frame in flight,
    // or one for every frame. Only the descriptor: Upload and GetStaticBuffer don't know them. Call it while no frame
    // in flight uses the sets (at creation, or after a wait for the queue).
    void BindBuffers(VulkanDevice& device, uint32_t binding, std::span<const VulkanBuffer> perFrame, vk::DeviceSize range)
    {
        m_Descriptors.Write(device, binding, perFrame, range);
    }
    void BindBuffer(VulkanDevice& device, uint32_t binding, const VulkanBuffer& buffer, vk::DeviceSize range)
    {
        m_Descriptors.Write(device, binding, buffer, range);
    }
    // Points an acceleration structure binding at `structure`, in every frame's set: call it again whenever the
    // structure is recreated, and only while no frame in flight uses the sets (after a wait for the queue).
    bool SetAccelerationStructure(VulkanDevice& device, uint32_t binding, const VulkanAccelerationStructure& structure)
    {
        GramCheck(device.HasRayQuery() && structure.IsValid(), "{}: binding {}: no acceleration structure to bind", Params::Shader, binding);
        m_Descriptors.Write(device, binding, structure.Get());
        return true;
    }
    // Set 2 (texture_array): its sampler at binding 0 and the textures at 1, written once, before a frame uses them.
    void SetTextures(VulkanDevice& device, vk::Sampler sampler, std::span<const VulkanImage> textures)
    {
        static_assert(HasTextures, "SetTextures: this pass has no texture_array in its .pass.ron");
        GramCheckVoid(textures.size() <= MaxTextures, "{}: invalid number of textures, requested {}, available {}", Params::Shader, textures.size(), MaxTextures);

        m_TextureDescriptors->Write(device, 0, sampler);
        m_TextureDescriptors->Write(device, 1, textures);
    }

    // A pass whose .pass.ron has acceleration structures has a second shader, Params::RayQueryShader (compiled with
    // GRAM_RAY_QUERY): its pipeline, with the same layouts, made only on a device with ray queries. Which of the two
    // records is the derived pass's choice (UseRayQuery), made in OnPrepare.
    bool SetRayQueryShader(VulkanDevice& device, const VulkanShader& shader)
    {
        GramCheck(device.HasRayQuery(), "{}: no ray queries on this device, the ray query variant isn't made", Params::Shader);
        m_RayQueryPipeline = CreatePipeline(device, shader, vk::Format::eUndefined, std::array { m_Descriptors.GetLayout(), m_ImageDescriptors.GetLayout() });
        GramCheck(m_RayQueryPipeline.IsValid(), "{}: the ray query variant's pipeline was not created", Params::Shader);
        return true;
    }
    bool HasRayQueryPipeline() const { return m_RayQueryPipeline.IsValid(); }

protected:
    static constexpr uint32_t ImageCount  = Params::InputCount + Params::OutputCount;
    static constexpr uint32_t MaxTextures = 1024;   // the bindless array's slots (set 2)
    static constexpr uint32_t Set0Count   = static_cast<uint32_t>(std::ranges::count_if(Params::Bindings, [](const PassBinding& b) { return b.Set == 0; }));
    static constexpr bool     HasTextures = std::ranges::any_of(Params::Bindings, [](const PassBinding& b) { return b.Set == 2; });
    static constexpr uint32_t SetCount    = HasTextures ? 3 : 2;

    // Set 2's flags, in its bindings' order: the sampler (none), then the array (bindless).
    static constexpr std::array<vk::DescriptorBindingFlags, 2> TextureFlags
    {
        vk::DescriptorBindingFlags {},
        vk::DescriptorBindingFlagBits::ePartiallyBound | vk::DescriptorBindingFlagBits::eVariableDescriptorCount,
    };
    static constexpr bool HasUniform  = std::ranges::any_of(    // A
        Params::Bindings.cbegin(), Params::Bindings.cend(), [](const Gram::PassBinding& binding)
        {
            return binding.Resource == PassResource::Uniform;
        }
    );
    static constexpr PassResource ImageResource(uint32_t binding)
    {
        auto found = std::find_if(Params::Bindings.begin(), Params::Bindings.end(), [binding](const Gram::PassBinding& passBinding)
        {
            return passBinding.Set == 1 && passBinding.Binding == binding;
        });

        if (found != Params::Bindings.end()) return found->Resource;
        return {};
    }
    static constexpr vk::DescriptorType ToDescriptorType(PassResource resource) // B
    {
        vk::DescriptorType type = vk::DescriptorType::eUniformBuffer;

        switch (resource)
        {
        case PassResource::Uniform:
            type = vk::DescriptorType::eUniformBuffer;
            break;
        case PassResource::Buffer:
            type = vk::DescriptorType::eStorageBuffer;
            break;
        case PassResource::SampledImage:
            type = vk::DescriptorType::eCombinedImageSampler;
            break;
        case PassResource::StorageImage:
            type = vk::DescriptorType::eStorageImage;
            break;
        case PassResource::AccelerationStructure:
            type = vk::DescriptorType::eAccelerationStructureKHR;
            break;
        case PassResource::Sampler:
            type = vk::DescriptorType::eSampler;
            break;
        case PassResource::TextureArray:
            type = vk::DescriptorType::eSampledImage;
            break;
        }

        return type;
    }
    // An acceleration structure's binding only on a device with ray queries: without the extension its descriptor
    // type doesn't exist, and the plain shader variant (no GRAM_RAY_QUERY) doesn't declare it anyway.
    static std::vector<vk::DescriptorSetLayoutBinding> LayoutBindings(const VulkanDevice& device, uint32_t set) // C
    {
        std::vector<vk::DescriptorSetLayoutBinding> layoutBindings;
        for (const Gram::PassBinding& binding: Params::Bindings)
        {
            if (binding.Set != set) continue;
            if (binding.Resource == PassResource::AccelerationStructure && !device.HasRayQuery()) continue;

            layoutBindings.push_back(vk::DescriptorSetLayoutBinding {
                .binding         = binding.Binding,
                .descriptorType  = ToDescriptorType(binding.Resource),
                .descriptorCount = binding.Resource == PassResource::TextureArray ? MaxTextures : 1,
                .stageFlags      = ShaderStages
            });
        }

        return layoutBindings;
    }
    // Every stage that may read a binding: the descriptor layouts' stageFlags.
    static constexpr vk::ShaderStageFlags ShaderStages =
        Params::Stage == PassStage::Compute    ? vk::ShaderStageFlags(vk::ShaderStageFlagBits::eCompute) :
        Params::Stage == PassStage::RayTracing ? vk::ShaderStageFlagBits::eRaygenKHR | vk::ShaderStageFlagBits::eMissKHR | vk::ShaderStageFlagBits::eClosestHitKHR
                                               | vk::ShaderStageFlagBits::eAnyHitKHR | vk::ShaderStageFlagBits::eIntersectionKHR
                                               : vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;

    // Where the shader reads its images and writes its storage outputs: the barriers' destination stage.
    static constexpr vk::PipelineStageFlags2 ShaderPipelineStage =
        Params::Stage == PassStage::Compute    ? vk::PipelineStageFlags2(vk::PipelineStageFlagBits2::eComputeShader) :
        Params::Stage == PassStage::RayTracing ? vk::PipelineStageFlags2(vk::PipelineStageFlagBits2::eRayTracingShaderKHR)
                                               : vk::PipelineStageFlags2(vk::PipelineStageFlagBits2::eFragmentShader);

    // Both sets' layouts, in set order: what a pipeline layout for this pass is made from (a RayTracing pass's own).
    std::array<vk::DescriptorSetLayout, SetCount> GetSetLayouts() const
    {
        if constexpr (HasTextures) return { m_Descriptors.GetLayout(), m_ImageDescriptors.GetLayout(), m_TextureDescriptors->GetLayout() };
        else                       return { m_Descriptors.GetLayout(), m_ImageDescriptors.GetLayout() };
    }

    static VulkanPipeline CreatePipeline(VulkanDevice& device, const VulkanShader& shader, vk::Format outputFormat, std::span<const vk::DescriptorSetLayout> layouts)
    {
        if constexpr (Params::Stage == PassStage::Compute)
        {
            return VulkanPipeline::Compute(device, shader, layouts);
        }
        else if constexpr (Params::Stage == PassStage::Raster)
        {
            return VulkanPipeline::Graphics(device, shader, layouts, outputFormat, VertexBuffer::VertexInputInfo);
        }
        else
        {
            return VulkanPipeline();   // RayTracing: made by the derived pass, from its own shader groups
        }
    }

    template <typename Element>
    void CreateBuffer(VulkanDevice& device, uint32_t binding, uint32_t capacity)
    {
        BufferSlot& slot = m_Buffers[binding];
        slot.PerFrame    = VulkanBuffer::Create<StorageBuffer<Element>>(device, capacity);
        slot.Capacity    = capacity;
        slot.ElementType = &ElementTag<Element>;

        m_Descriptors.Write(device, binding, slot.PerFrame, capacity * sizeof(Element));
    }

    // A device-local buffer holding `data`, uploaded once through a staging buffer and read by every frame in flight;
    // nothing writes it after (Upload refuses it). Empty data still gets one element: Vulkan has no empty buffer.
    // `buildInput`: also what an acceleration structure is built from, reached by its address (GetStaticBuffer(binding)
    // .GetDeviceAddress()); only on a device with ray queries, a plain static buffer otherwise.
    template <typename Element>
    bool CreateStaticBuffer(VulkanDevice& device, uint32_t binding, std::span<const Element> data, bool buildInput = false)
    {
        const Element none {};
        const std::span<const Element> contents = data.empty() ? std::span<const Element>(&none, 1) : data;

        BufferSlot& slot = m_Buffers[binding];
        slot.Static      = (buildInput && device.HasRayQuery())
                         ? VulkanBuffer::Create<AccelerationStructureInput<Element>>(device, contents)
                         : VulkanBuffer::Create<StaticStorageBuffer<Element>>(device, contents);
        slot.Capacity    = static_cast<uint32_t>(data.size());
        slot.ElementType = &ElementTag<Element>;
        GramCheck(slot.Static.IsValid(), "{}: binding {}'s static buffer was not created", Params::Shader, binding);

        m_Descriptors.Write(device, binding, slot.Static, contents.size() * sizeof(Element));
        return true;
    }

    // The buffer CreateStaticBuffer made for `binding` (invalid if none): its address, for a build that reads it.
    const VulkanBuffer& GetStaticBuffer(uint32_t binding) const { return m_Buffers[binding].Static; }

    // Which pipeline Record binds: the ray query variant's (when it was made) or the plain one. The variant reads
    // the acceleration structures, so choose it only once they're bound.
    void UseRayQuery(bool use) { m_UseRayQuery = use; }
    bool IsUsingRayQuery() const { return m_UseRayQuery && m_RayQueryPipeline.IsValid(); }

    // Copies `data` into this frame's buffer. With a version (any number that changes whenever the data does), only
    // when this frame's copy holds an older one: a scene that didn't change isn't copied again, frame after frame.
    template <typename Element>
    bool Upload(VulkanPass::Context ctx, uint32_t binding, std::span<const Element> data, std::optional<uint64_t> version = std::nullopt)
    {
        BufferSlot& slot = m_Buffers[binding];
        GramCheck(slot.ElementType == &ElementTag<Element>, "{}: binding {} holds another element type", Params::Shader, binding);
        GramCheck(!slot.Static.IsValid(), "{}: binding {} is static, written once at creation", Params::Shader, binding);
        GramCheck(data.size() <= slot.Capacity, "{}: binding {} holds a different number of elements", Params::Shader, binding);

        const uint32_t frame = ctx.ActiveFrame.FrameIndex;
        if (version)
        {
            if (slot.Versions[frame] == *version) return true;   // this frame's copy is already that data
            slot.Versions[frame] = *version;
        }

        if (data.empty()) return true;
        slot.PerFrame[frame].template Map<Element, VulkanBuffer::Access::Write>().Write(data.data(), 0, data.size());
        return true;
    }

public:
    bool Record(vk::CommandBuffer cmd, VulkanPass::Context ctx) override
    {
        // 1. The derived pass first: resizing an output recreates its image (a new generation), seen below.
        if (!OnPrepare(ctx)) return false;

        // 2. Set 1: point each binding at its image (again when the image was recreated), then bring the image
        //    into the layout the shader uses it in.
        // Storage images are written by compute shaders, or by a ray tracing pipeline's.
        constexpr vk::PipelineStageFlags2 readStage  = ShaderPipelineStage;
        constexpr vk::PipelineStageFlags2 writeStage = Params::Stage == PassStage::RayTracing ? ShaderPipelineStage
                                                                                              : vk::PipelineStageFlags2(vk::PipelineStageFlagBits2::eComputeShader);
        for (uint32_t i = 0; i < m_Images.size(); i++)
        {
            ImageSlot& slot = m_Images[i];

            if (slot.Fixed)   // never recreated, already readable: written once, no transition
            {
                if (!slot.Generation)
                {
                    m_ImageDescriptors.Write(ctx.Device, i, *slot.Fixed);
                    slot.Generation = 0;
                }

                continue;
            }

            GramCheck(slot.Target && slot.Target->GetImage().IsValid(), "{}: image {} was not set", Params::Shader, i);
            VulkanImage& image = slot.Target->GetImage();

            // Written by the shader (RWTexture2D) or read by it (Texture2D): everything else follows from that.
            const bool storage = ImageResource(i) == PassResource::StorageImage;
            const auto layout  = storage ? vk::ImageLayout::eGeneral : vk::ImageLayout::eShaderReadOnlyOptimal;

            if (slot.Generation != slot.Target->GetGeneration())
            {
                // Safe now: a target recreates its image only after a waitIdle, so no frame still uses these sets.
                m_ImageDescriptors.Write(ctx.Device, i, image, layout);
                slot.Generation = slot.Target->GetGeneration();
            }

            if (storage) image.Transition(cmd, layout, writeStage, vk::AccessFlagBits2::eShaderStorageWrite);
            else         image.Transition(cmd, layout, readStage,  vk::AccessFlagBits2::eShaderSampledRead);
        }

        // 3. Set 0's uniform: the derived pass fills it, the base copies it into this frame's buffer.
        if constexpr (HasUniform)
        {
            Params params {};
            Fill(params, ctx);
            m_Uniforms[ctx.ActiveFrame.FrameIndex].template Map<Params, VulkanBuffer::Access::Write>().Write(&params, 0, 1);
        }

        // 4. The pipeline and both sets, for this frame.
        const uint32_t frame = ctx.ActiveFrame.FrameIndex;
        VulkanPipeline& pipeline = IsUsingRayQuery() ? m_RayQueryPipeline : m_Pipeline;
        GramCheck(pipeline.IsValid(), "{}: no pipeline to record with", Params::Shader);
        pipeline.Bind(cmd);
        if constexpr (HasTextures) pipeline.BindDescriptorSets(cmd, 0, std::array { m_Descriptors.Get(frame), m_ImageDescriptors.Get(frame), m_TextureDescriptors->Get(frame) });
        else                       pipeline.BindDescriptorSets(cmd, 0, std::array { m_Descriptors.Get(frame), m_ImageDescriptors.Get(frame) });

        // 5. What only this pass knows: the dispatch or the draw.
        return OnRecord(cmd, ctx);
    }

protected:
    virtual bool OnPrepare(VulkanPass::Context ctx) { return true; }
    virtual void Fill(Params& params, VulkanPass::Context ctx) { }
    virtual bool OnRecord(vk::CommandBuffer cmd, VulkanPass::Context ctx) = 0;

    std::array<VulkanBuffer, vkMaxFramesInFlight> m_Uniforms;
    std::array<ImageSlot, ImageCount>             m_Images;
    std::array<BufferSlot, Set0Count>             m_Buffers;
    VulkanDescriptors                             m_Descriptors;        // set 0
    VulkanDescriptors                             m_ImageDescriptors;   // set 1
    std::optional<VulkanDescriptors>              m_TextureDescriptors; // set 2, only when HasTextures
    VulkanPipeline                                m_Pipeline;           // D
    VulkanPipeline                                m_RayQueryPipeline;   // Params::RayQueryShader's, when SetRayQueryShader made it
    bool                                          m_UseRayQuery = false;
};

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_VULKAN_RENDERER