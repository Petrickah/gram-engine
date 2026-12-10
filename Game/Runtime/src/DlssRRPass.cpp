#include "DlssRRPass.hpp"

#include "RayTracingScene.hpp"

#include "Gram/Logging/GramLogger.hpp"

#include <cmath>
#include <glm/ext/matrix_clip_space.hpp>

#ifdef GRAM_DLSS_ENABLED

namespace
{
    // A target as DLSS is told about it: the layout it was just transitioned to, and what it was created for.
    Gram::Streamline::DlssImage Describe(Gram::VulkanRenderTarget& target)
    {
        Gram::VulkanImage& image = target.GetImage();
        return Gram::Streamline::DlssImage {
            .Image  = image.GetHandle(),
            .View   = image.GetView(),
            .Layout = image.GetState().Layout,
            .Extent = image.GetExtent(),
            .Format = target.GetFormat(),
            .Usage  = target.GetUsage(),
        };
    }

    // What DLSS reads: sampled, by its compute shaders.
    void ForReading(vk::CommandBuffer cmd, Gram::VulkanRenderTarget& target)
    {
        target.GetImage().Transition(cmd, vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderSampledRead);
    }
}

DlssRRPass::DlssRRPass(Gram::VulkanDevice& device, Gram::Streamline& streamline, RayTracingScene& scene, std::shared_ptr<Gram::VulkanRenderTarget> sizeOf)
    : m_Device(device)
    , m_Streamline(streamline)
    , m_Scene(scene)
    , m_SizeOf(std::move(sizeOf))
{
    GramCheckVoid(m_SizeOf, "DlssRRPass: no image to follow");

    // DLSS writes it as a storage image; the ToneMapping after it samples it; a bypass blits into it.
    constexpr vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled
                                        | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst;
    m_Output = std::make_shared<Gram::VulkanRenderTarget>(device, m_SizeOf->GetImage().GetExtent(), vk::Format::eR16G16B16A16Sfloat, usage);
}

DlssRRPass::~DlssRRPass()
{
    // The renderer waited for the device before destroying the passes.
    if (m_Allocated) m_Streamline.FreeResources();   // never evaluated (the OIDN chain): nothing to free, and Streamline says eErrorInvalidParameter
}

void DlssRRPass::SetMode(Mode mode)
{
    if (mode == m_Mode) return;
    m_Mode          = mode;
    m_CachedExtent.reset();
    m_FreeResources = true;   // DLSS's feature was made for the old mode's render resolution
    m_Reset         = true;
}

std::optional<vk::Extent2D> DlssRRPass::GetRenderExtent(vk::Extent2D target)
{
    if (m_CachedExtent && m_CachedExtent->Mode == m_Mode && m_CachedExtent->Target == target) return m_CachedExtent->Render;

    const std::optional<vk::Extent2D> render = m_Streamline.GetRenderExtent(m_Mode, target);
    if (!render) return std::nullopt;   // not cached: asked again next frame (e.g. before Streamline is ready)

    GramInfo("DLSS RR {}: {}x{} -> {}x{}", ModeNames[static_cast<uint32_t>(m_Mode)], render->width, render->height, target.width, target.height);
    m_CachedExtent = CachedExtent { .Mode = m_Mode, .Target = target, .Render = *render };
    return render;
}

void DlssRRPass::Leave()
{
    // Called from the UI, which is drawn while this frame's command buffer is being recorded: DlssRR may already have
    // recorded DLSS's dispatches into it, and freeing now would destroy what they use (the buffer turns invalid, the
    // submit fails). Freed by OnPresented, once this frame is submitted.
    m_Reset         = true;
    m_FreeResources = true;
}

bool DlssRRPass::OnPresented()
{
    // Called for every pass, active or not, after the frame was submitted: waitIdle now waits for it too.
    if (!m_FreeResources) return true;
    m_FreeResources = false;
    if (!m_Allocated) return true;   // nothing evaluated since the last free
    GramVulkanCheck(static_cast<vk::Device>(m_Device.GetLogicalDevice()).waitIdle(), "DlssRR: waiting for the device failed");
    m_Streamline.FreeResources();
    m_Allocated = false;
    return true;
}

bool DlssRRPass::Record(vk::CommandBuffer cmd, Gram::VulkanPass::Context)
{
    GramCheck(m_Streamline.IsSupported(), "DlssRR: DLSS Ray Reconstruction isn't supported");

    // The output follows the scene target; a new one has no history.
    m_Output->RequestExtent(m_SizeOf->GetImage().GetExtent());
    if (m_Output->ApplyRequestedExtent()) m_Reset = true;

    // A new ray tracer output (its resolution changed): DLSS's history is of the old one.
    const uint64_t generation = m_Scene.GetOutputColor()->GetGeneration();
    if (m_InputGeneration != generation) { m_InputGeneration = generation; m_Reset = true; }
    // Not on the scene's HasChanged: it's true at every frame anything moves, and RR follows motion through the
    // vectors. A cut (a capture, a recording) calls Restart.

    ForReading(cmd, *m_Scene.GetOutputColor());
    ForReading(cmd, *m_Scene.GetOutputDepth());
    ForReading(cmd, *m_Scene.GetOutputMotion());
    ForReading(cmd, *m_Scene.GetOutputAlbedo());
    ForReading(cmd, *m_Scene.GetOutputSpecularAlbedo());
    ForReading(cmd, *m_Scene.GetOutputNormal());
    m_Output->GetImage().Transition(cmd, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite);

    const Gram::Streamline::DlssFrame frame = BuildFrame();
    // A new index every frame, evaluated or not: Streamline's frame token is per index, and a failed frame's constants
    // stay set on it (eErrorDuplicatedConstants on every frame after).
    m_FrameIndex++;
    const bool evaluated = m_Streamline.Evaluate(cmd, frame);
    if (!evaluated) return false;
    m_Allocated = true;

    // DLSS's own state isn't ours: the passes after this one bind their pipelines and sets again (manual hooking).
    m_Frames = m_Reset ? 1 : m_Frames + 1;
    m_Reset  = false;
    if (m_OnFrame) m_OnFrame(m_Frames);
    return true;
}

bool DlssRRPass::Bypass(vk::CommandBuffer cmd, Gram::VulkanPass::Context)
{
    m_Output->RequestExtent(m_SizeOf->GetImage().GetExtent());
    m_Output->ApplyRequestedExtent();
    m_Scene.GetOutputColor()->GetImage().Blit(cmd, m_Output->GetImage().GetState(), vk::Filter::eLinear);
    m_Reset = true;   // enabled again: the history is stale
    return true;
}

Gram::Streamline::DlssFrame DlssRRPass::BuildFrame()
{
    const RayTracingParams& params = m_Scene.GetParams();
    const vk::Extent2D      render = m_Scene.GetExtent();

    Gram::Streamline::DlssFrame frame {
        .FrameIndex      = m_FrameIndex,
        .Mode            = m_Mode,
        .Color           = Describe(*m_Scene.GetOutputColor()),
        .Output          = Describe(*m_Output),
        .Depth           = Describe(*m_Scene.GetOutputDepth()),
        .Motion          = Describe(*m_Scene.GetOutputMotion()),
        .DiffuseAlbedo   = Describe(*m_Scene.GetOutputAlbedo()),
        .SpecularAlbedo  = Describe(*m_Scene.GetOutputSpecularAlbedo()),
        .NormalRoughness = Describe(*m_Scene.GetOutputNormal()),
    };

    // The jitter: ours is where the scene sampled, in pixels from the centre (y down); DLSS wants it negated on both
    // axes (tried 2026-12-10: either sign kept shakes a still image, both flipped it's as steady as without jitter).
    // Our motion is this frame's position minus the last one's, in pixels;
    // DLSS wants the last one's minus this one's, normalized: -1 / size.
    frame.Jitter      = -m_Scene.GetJitter();
    frame.MotionScale = glm::vec2(-1.0f / static_cast<float>(render.width), -1.0f / static_cast<float>(render.height));

    frame.CameraPosition = params.Position;
    frame.CameraForward  = params.Forward;
    frame.CameraUp       = params.Up;
    frame.CameraRight    = params.Right;
    frame.FovY           = 2.0f * std::atan(params.TanHalfFovY);
    frame.Aspect         = params.Aspect;
    frame.Near           = 0.01f;
    frame.Far            = 1000.0f;
    frame.Reset          = m_Reset;

    FillMatrices(frame);
    return frame;
}

void DlssRRPass::FillMatrices(Gram::Streamline::DlssFrame& frame) const
{
    // The camera's basis (right, up, forward) is left-handed, as Streamline's view space is: x right, y up, z forward.
    // So its columns, with the position, are the view-to-world matrix, and the projection is a left-handed one with
    // depth in [0, 1], without the jitter (Constants::jitterOffset carries it). Last frame's from the uniform's prev_*
    // vectors (Task 5.6: the scene's own on the first frame, which resets anyway); the FOV isn't kept, so the same
    // projection.
    glm::mat4 viewToWorld = glm::mat4(
        glm::vec4(frame.CameraRight,    0.0f),
        glm::vec4(frame.CameraUp,       0.0f),
        glm::vec4(frame.CameraForward,  0.0f),
        glm::vec4(frame.CameraPosition, 1.0f)
    );

    const RayTracingParams& params = m_Scene.GetParams();
    glm::mat4 prevViewToWorld = glm::mat4(
        glm::vec4(params.PrevRight,    0.0f),
        glm::vec4(params.PrevUp,       0.0f),
        glm::vec4(params.PrevForward,  0.0f),
        glm::vec4(params.PrevPosition, 1.0f)
    );

    frame.WorldToView     = glm::inverse(viewToWorld);
    frame.ViewToClip      = glm::perspectiveLH_ZO(frame.FovY, frame.Aspect, frame.Near, frame.Far);
    frame.PrevWorldToView = glm::inverse(prevViewToWorld);
    frame.PrevViewToClip  = glm::perspectiveLH_ZO(frame.FovY, frame.Aspect, frame.Near, frame.Far);
}

#endif // #ifdef GRAM_DLSS_ENABLED
