#include "Gram/EntryPoint.hpp"
#include "Gram/Application/GLFWApplication.hpp"
#include "Gram/Logging/GramLogger.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Renderer/VulkanShader.hpp"
#include "Gram/Scripting/Assets/Mesh.hpp"
#include "Gram/Scripting/ECS/World.hpp"
#include "Gram/Scripting/GameAPI.hpp"
#include "Gram/Editor/Editor.hpp"
#include "Gram/Editor/InspectorPanel.hpp"

#include "Components.generated.hpp"
#include "Passes.generated.hpp"
#include "PostProcessPass.hpp"
#include "RayTracePass.hpp"
// #include "TrianglePass.hpp"

#include <array>
#include <cstdlib>
#include <optional>
#include <cstddef>
#include <imgui.h>
#include <memory>
#include <vector>

static Gram::Material ToMaterialComponent(const Gram::MeshStore::Material& material)
{
    return Gram::Material
    {
        .Albedo       = material.Albedo,
        .Metallic     = material.Metallic,
        .Emission     = material.Emission,
        .Roughness    = material.Roughness,
        .Transmission = material.Transmission.x,
        .Ior          = material.Ior,
    };
}

class RuntimeApplication : public Gram::GLFWApplication
{
public:
    RuntimeApplication(const Gram::GLFWApplicationSpecification& spec) : GLFWApplication(spec), m_Workspace(spec.m_Workspace)
    {
        GramCheckVoid(RegisterLayer<Gram::World>(m_World), "couldn't instantiate the Game World");
        GramCheckVoid(RegisterLayer<Gram::GameAPILoader>(m_GameAPI, *m_World, spec.m_Workspace, "GameLogic"), "couldn't load the Game API: GameLogic");
        GramCheckVoid(RegisterLayer<Gram::MeshStore>(m_MeshStore), "couldn't instantiate the Mesh Store");

        const Gram::Greeting greeting = { .Text = "Hello world!" };

        if (m_MeshStore->LoadScene(spec.m_Workspace / "scenes", "random-objects.obj"))
        {
            const auto& objects     = m_MeshStore->GetObjects();
            const auto& materials = m_MeshStore->GetMaterials();

            for (uint32_t i = 0; i < objects.size(); i++)
            {
                Gram::ObjectID entity = m_World->CreateEntity();
                m_World->Add<Gram::Mesh>(entity, { .Object = i });
                m_World->Add<Gram::Material>(entity, ToMaterialComponent(materials[objects[i].Material]));
            }
        }
        
        // No lights of our own: random-objects.blend lights the scene with its HDR sky only (its three point lights
        // are disabled for rendering), and the sky's sun becomes a light by itself (RayTracePass, SkySun.hpp).

        m_GreetingEntity = m_World->CreateEntity();
        GramInfo("Greeting Entity: Index {}, Generation {}", m_GreetingEntity.Index, m_GreetingEntity.Generation);
        m_World->AddComponent(m_GreetingEntity, &Gram::GreetingDescriptor, &greeting);

        // After the World and the loader: the panels keep references to them.
        GramImGuiOnly(RegisterPanels());

        GramVulkanOnly(RegisterPasses(spec));
    }

private:
#ifdef GRAM_VULKAN_RENDERER
    // The game's render passes, drawn in the order they're added, before the editor's UI.
    void RegisterPasses(const Gram::GLFWApplicationSpecification& spec)
    {
        GramCheckVoid(m_VulkanRenderer, "couldn't register the render passes: no Vulkan renderer");

        Gram::VulkanDevice& device = m_VulkanRenderer->GetDevice();

        const Gram::VulkanShader shader = Gram::VulkanShader::Compute(spec.m_Workspace, RayTracerParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        RayTracePass& rayTracePass = m_VulkanRenderer->AddPass<RayTracePass>(spec.m_Workspace / "textures" / "autumn_field_puresky_4k.hdr", device, shader, *m_World, *m_MeshStore, m_VulkanRenderer->GetSceneTarget());

#ifdef GRAM_IMGUI_ENABLED
        rayTracePass.RegisterPanels(m_Editor);
        m_VulkanRenderer->SetBenchmarkSettings([&rayTracePass](Gram::BenchmarkRecorder::Settings& settings) { rayTracePass.AppendBenchmarkSettings(settings); });
#else
        rayTracePass.GenerateBookScene();
#endif // #ifdef GRAM_IMGUI_ENABLED

        const Gram::VulkanShader accumulate = Gram::VulkanShader::Graphics(spec.m_Workspace, AccumulateParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        auto& accumulatePass = m_VulkanRenderer->AddPass<PostProcessPass<AccumulateParams>>(device, accumulate, std::vector { rayTracePass.GetOutput() }, vk::Format::eR32G32B32A32Sfloat, [this, &state = m_Accumulation, &rayTracePass](const PostProcessPass<AccumulateParams>::Context& ctx)
        {
            if (state.Reset || ctx.OutputRecreated || rayTracePass.ConsumeSceneChanged()) { state.FrameCount = 0; state.Reset = false; }
            if (m_AutoCapture)
            {
                if (!m_AutoCapture->Requested && state.FrameCount == m_AutoCapture->Frames)
                {
                    m_VulkanRenderer->RequestScreenshot(m_AutoCapture->Path);
                    m_AutoCapture->Requested = true;
                }
                else if (m_AutoCapture->Requested && state.FrameCount >= m_AutoCapture->Frames + 2) glfwSetWindowShouldClose(GetWindow(), GLFW_TRUE);
            }
            return AccumulateParams { .FrameCount = state.FrameCount++ };
        });

        // GRAM_CAPTURE="<frames>:<file.png>": a render without the editor's hands, for comparisons. The scene at a
        // fixed 1920x1080 (the Blender render's size), saved once <frames> frames are accumulated, then the window closes.
        if (const char* capture = std::getenv("GRAM_CAPTURE"))
        {
            const std::string value = capture;
            const size_t      colon = value.find(':');
            if (colon != std::string::npos)
            {
                m_AutoCapture = AutoCapture { .Frames = static_cast<uint32_t>(std::stoul(value.substr(0, colon))), .Path = value.substr(colon + 1) };
                m_VulkanRenderer->GetSceneTarget()->SetFixedExtent(vk::Extent2D { 1920, 1080 });
                GramInfo("GRAM_CAPTURE: {} after {} frames", m_AutoCapture->Path.string(), m_AutoCapture->Frames);
            }
        }

        // After the accumulation (it blurs the clean image), before Resample (at the depth output's resolution).
        // Set 1: binding 0 = the accumulated color, binding 1 = the ray tracer's depth (metres along the camera's axis).
        const Gram::VulkanShader dof = Gram::VulkanShader::Graphics(spec.m_Workspace, DepthOfFieldParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        auto& dofPass = m_VulkanRenderer->AddPass<PostProcessPass<DepthOfFieldParams>>(device, dof, std::vector { accumulatePass.GetOutput(), rayTracePass.GetOutputDepth() }, vk::Format::eR32G32B32A32Sfloat, [&rayTracePass](const PostProcessPass<DepthOfFieldParams>::Context& ctx)
        {
            const CameraControls& c = rayTracePass.GetCameraControls();

            // The same lens as the ray tracer's (RayTracePass::Record): a full-frame sensor, the focal length
            // its FOV needs, the aperture's diameter A = f / N. A point at depth d is focused behind the sensor,
            // so it lands as a disc of diameter A * f * |d - s| / (d * (s - f)) on it (s = focus distance);
            // divided by the sensor's height, times the image's height in pixels, it's in pixels.
            constexpr float sensorHeight = 0.024f;
            const     float focalLength  = (sensorHeight * 0.5f) / std::tan(glm::radians(c.FovY) * 0.5f);
            const     float aperture     = focalLength / c.FStop;
            const     float focus        = std::max(c.FocusDistance, focalLength * 1.01f);   // s > f, or nothing focuses
            const     float cocScale     = aperture * focalLength / (focus - focalLength)
                                         / sensorHeight * static_cast<float>(ctx.InputExtent.height) * c.BokehScale;

            return DepthOfFieldParams {
                .TexelSize     = 1.0f / glm::vec2(ctx.InputExtent.width, ctx.InputExtent.height),
                .FocusDistance = focus,
                .CocScale      = cocScale,
                .MaxCoc        = 64.0f,   // pixels of the 2x image: bounds the shader's loop
                .Enabled       = c.PostProcessDoF ? 1u : 0u,
            };
        });

        // Tone mapping: the HDR image (lights and highlights over 1) brought into [0, 1) along a curve instead of
        // clipped, after the accumulation and the depth of field (they need the real light) and before Resample
        // and Sharpen (FSR 1 expects [0, 1]). Its settings are the Ray Tracer panel's; disabled in the Profiler,
        // it's a copy: the image clipped at 1, as before it existed.
        const Gram::VulkanShader toneMapping = Gram::VulkanShader::Graphics(spec.m_Workspace, ToneMappingParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        auto& toneMap = m_VulkanRenderer->AddPass<PostProcessPass<ToneMappingParams>>(device, toneMapping, std::vector { dofPass.GetOutput() }, vk::Format::eR32G32B32A32Sfloat, [&rayTracePass](const PostProcessPass<ToneMappingParams>::Context&)
        {
            const RayTracePass::ToneMappingControls& t = rayTracePass.GetToneMapping();
            return ToneMappingParams {   // RayTracePass::ToneCurve's numbers
                .Curve      = static_cast<uint32_t>(t.Curve),
                .Exposure   = t.Exposure,
                .Contrast   = t.Contrast,
                .Saturation = t.Saturation
            };
        });

        // Resample: from the ray tracer's resolution to the screen's, into an image of the scene's size. Over
        // 100% it averages (SSAA); under, it magnifies, bilinearly or with FSR 1's EASU.
        const Gram::VulkanShader resample = Gram::VulkanShader::Graphics(spec.m_Workspace, ResampleParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        auto& resamplePass = m_VulkanRenderer->AddPass<PostProcessPass<ResampleParams>>(device, resample, std::vector { toneMap.GetOutput() }, vk::Format::eR32G32B32A32Sfloat, m_VulkanRenderer->GetSceneTarget(), [&rayTracePass](const PostProcessPass<ResampleParams>::Context& ctx)
        {
            const glm::vec2 in  = glm::vec2(ctx.InputExtent.width,  ctx.InputExtent.height);
            const glm::vec2 out = glm::vec2(ctx.OutputExtent.width, ctx.OutputExtent.height);

            // FsrEasuCon (ffx_fsr1.h), the input being the whole image: con0 maps a screen pixel to the input's
            // pixel grid; con1..con3 are the offsets, in UV, of the 4 gathers around it (its 12-texel kernel).
            return ResampleParams {
                .TexelSize   = 1.0f / in,
                .ScaleFactor = in.x / out.x,
                .Mode        = rayTracePass.UsesFsr() ? 1u : 0u,
                .EasuCon0    = glm::vec4(in.x / out.x, in.y / out.y, 0.5f * in.x / out.x - 0.5f, 0.5f * in.y / out.y - 0.5f),
                .EasuCon1    = glm::vec4( 1.0f / in.x,  1.0f / in.y, 1.0f / in.x, -1.0f / in.y),
                .EasuCon2    = glm::vec4(-1.0f / in.x,  2.0f / in.y, 1.0f / in.x,  2.0f / in.y),
                .EasuCon3    = glm::vec4( 0.0f,         4.0f / in.y, 0.0f,         0.0f),
            };
        });

        // Sharpen: FSR 1's RCAS on the magnified image, into the scene; a plain copy without FSR.
        const Gram::VulkanShader sharpen = Gram::VulkanShader::Graphics(spec.m_Workspace, SharpenParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        m_VulkanRenderer->AddPass<PostProcessPass<SharpenParams>>(device, sharpen, std::vector { resamplePass.GetOutput() }, m_VulkanRenderer->GetSceneTarget(), [&rayTracePass](const PostProcessPass<SharpenParams>::Context&)
        {
            return SharpenParams {
                .Sharpness = std::exp2(-rayTracePass.GetSharpening()),   // stops below the strongest → RCAS's linear strength
                .Enabled   = rayTracePass.UsesFsr() ? 1u : 0u,
            };
        });

        // Kept for backwards compatibility: used to test graphics shaders / pipeline and upload data through buffers.
        // const Gram::VulkanShader triangle = Gram::VulkanShader::Graphics(spec.m_Workspace, DefaultParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        // m_VulkanRenderer->AddPass<TrianglePass>(spec.m_Workspace / "textures" / "texture.jpg", device, triangle, *m_VulkanRenderer->GetSceneTarget());
    }
#endif // #ifdef GRAM_VULKAN_RENDERER

    std::filesystem::path m_Workspace;   // the executable's folder: screenshots go in screenshots/ there
    Gram::ObjectID m_GreetingEntity = {};
    AccumulateParams m_Accumulation = {};

    // GRAM_CAPTURE: the screenshot is taken at the start of the frame after the request, so the window closes a frame later.
    struct AutoCapture { uint32_t Frames = 0; std::filesystem::path Path; bool Requested = false; };
    std::optional<AutoCapture> m_AutoCapture;
    std::shared_ptr<Gram::GameAPILoader> m_GameAPI;
    std::shared_ptr<Gram::World>         m_World;
    std::shared_ptr<Gram::MeshStore>     m_MeshStore;

#ifdef GRAM_IMGUI_ENABLED
    // The game's own window: what only this game has (the Greet button).
    void DrawGameUI()
    {
        ImGui::BeginDisabled(m_GameAPI->GetGameAPI() == nullptr);
        if (ImGui::Button("Greet")) m_GameAPI->Emit("greet", m_GreetingEntity);
        ImGui::EndDisabled();
    }

    // The scene's resolution (the viewport's own, or a fixed one shown letterboxed) and V-Sync.
    void DrawDisplayUI()
    {
        if (ImGui::CollapsingHeader("Viewport Settings", ImGuiTreeNodeFlags_DefaultOpen))
        {
            const std::shared_ptr<Gram::VulkanRenderTarget>& scene = m_VulkanRenderer->GetSceneTarget();
            const vk::Extent2D extent = scene->GetImage().GetExtent();

            ImGui::Text("Scene: %u x %u", extent.width, extent.height);
            
            static constexpr std::array<vk::Extent2D, 4> fixed { vk::Extent2D { 1280, 720 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 } };
            static constexpr std::array names { "Fit the viewport", "1280 x 720", "1920 x 1080", "2560 x 1440", "3840 x 2160" };
            int current = 0;   // index into names: 0 = no fixed size
            if (const std::optional<vk::Extent2D> pinned = scene->GetFixedExtent())
            {
                for (size_t i = 0; i < fixed.size(); i++) if (fixed[i] == *pinned) current = static_cast<int>(i) + 1;
            }
            if (ImGui::Combo("Resolution###Viewport", &current, names.data(), static_cast<int>(names.size())))
            {
                scene->SetFixedExtent(current == 0 ? std::nullopt : std::optional(fixed[current - 1]));   // applied next frame
            }

            bool vsync = m_VulkanRenderer->GetVSync();
            if (ImGui::Checkbox("V-Sync", &vsync)) m_VulkanRenderer->SetVSync(vsync);   // the swapchain is recreated next frame
            
            // The scene as it is, without the editor around it, at its own resolution: a PNG named after the time,
            // in screenshots/ next to the executable.
            ImGui::SameLine();
            if (ImGui::Button("Take Picture"))
            {
                const std::string name = std::format("{:%Y-%m-%d_%H-%M-%S}.png", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
                m_VulkanRenderer->RequestScreenshot(m_Workspace / "screenshots" / name);
            }
        }

        if (ImGui::CollapsingHeader("Window Settings", ImGuiTreeNodeFlags_DefaultOpen))
        {
            static constexpr std::array names { "Windowed", "Borderless", "Fullscreen" };
            
            Gram::GLFWApplicationWindowMode windowMode = GetWindowMode();
            int currentWindowMode = static_cast<int>(windowMode);   // index into names: 0 = Windowed

            Gram::GLFWApplicationVideoMode videoMode = GetFullscreenMode();
            if (videoMode.Width == 0) videoMode = GetDesktopMode();   // never fullscreen yet: the monitor's own
            if (ImGui::Combo("Window", &currentWindowMode, names.data(), static_cast<int>(names.size())))
            {
                windowMode = static_cast<Gram::GLFWApplicationWindowMode>(currentWindowMode);
                SetWindowMode(windowMode, videoMode);
            }
            
            ImGui::BeginDisabled(windowMode != Gram::GLFWApplicationWindowMode::Fullscreen);
            auto label = [](const Gram::GLFWApplicationVideoMode& mode)
            {
                return std::format("{} x {} @ {} Hz", mode.Width, mode.Height, mode.RefreshRate);
            };
            
            if (ImGui::BeginCombo("Resolution###WindowSettings", label(videoMode).c_str()))
            {
                for (const Gram::GLFWApplicationVideoMode& mode : GetVideoModes())
                {
                    const bool selected = (mode == videoMode);
                    if (ImGui::Selectable(label(mode).c_str(), selected))
                    {
                        SetWindowMode(windowMode, mode);
                    }
                    if (selected) ImGui::SetItemDefaultFocus();   // the open list scrolls to it
                }
                ImGui::EndCombo();
            }

            ImGui::EndDisabled();
        }
    }

    void RegisterPanels()
    {
        // The scene target: the editor's Viewport (Debug only) shows what the passes render into it.
        m_Editor = std::make_unique<Gram::Editor>(m_VulkanRenderer->GetImGuiApplication(), *m_World, *m_GameAPI, m_VulkanRenderer->GetSceneTarget(), &*m_VulkanRenderer);
        // The game's own panels: in Debug next to the engine's, in Release the only ones, to test the game with.
        m_Editor->AddPanel("Debug/Greeting", [this] { DrawGameUI(); });
        m_Editor->AddPanel("Debug/Display",  [this] { DrawDisplayUI(); });
        GramEditorOnly(m_Editor->GetInspector().Select(m_GreetingEntity));
    }

    std::unique_ptr<Gram::Editor>  m_Editor    = nullptr;
#endif // #ifdef GRAM_IMGUI_ENABLED
};

std::shared_ptr<Gram::Application> Gram::CreateApplication(int argc, char** argv)
{
    const bool  enableLogging  = true;
    const char* executableFile = argc > 0 ? argv[0] : nullptr;
    
    // Call into the logger entry point before handing off the application
    GramLoggerOnly(Gram::LoggerEntryPoint(enableLogging));
    
    return std::make_shared<RuntimeApplication>(
        Gram::GLFWApplicationSpecification {
            .m_EnableLogging = enableLogging,
            .m_WindowTitle   = "Gram Application with Vulkan",
            .m_Workspace     = Gram::GetExecutableDirectory(executableFile),
#ifdef GRAM_CONFIG_FINAL
            .m_WindowMode    = Gram::GLFWApplicationWindowMode::Borderless,   // the game: the whole screen, at its own mode
#else
            .m_WindowMode    = Gram::GLFWApplicationWindowMode::Windowed,     // the editor, or the game's panels under test
#endif
            .m_WindowSize    = glm::ivec2(1920, 1080),
        }
    );
}
