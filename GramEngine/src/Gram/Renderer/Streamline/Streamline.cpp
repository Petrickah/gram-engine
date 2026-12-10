#include "Gram/Renderer/Streamline/Streamline.hpp"
#include "Gram/Platform.hpp"

#ifdef GRAM_DLSS_ENABLED
#define NOMINMAX
#include <windows.h>
#include <vulkan/vulkan.h>
#include <sl.h>
#include <sl_helpers.h>
#include <sl_helpers_vk.h>
#include <sl_dlss_d.h>

GRAM_NAMESPACE_BEGIN

struct Streamline::Api
{
    explicit Api(const std::filesystem::path& path) : Library(path) {}

    DynamicLibrary                  Library;
    std::wstring                    LogDirectory;   // pathToLogsAndData points into it
    PFun_slInit*                    Init                   = nullptr;
    PFun_slShutdown*                Shutdown               = nullptr;
    PFun_slGetFeatureRequirements*  GetFeatureRequirements = nullptr;
    PFun_slSetVulkanInfo*           SetVulkanInfo          = nullptr;
    PFun_slIsFeatureSupported*      IsFeatureSupported     = nullptr;
    PFun_slGetFeatureFunction*      GetFeatureFunction     = nullptr;
    PFun_slGetNewFrameToken*        GetNewFrameToken       = nullptr;
    PFun_slSetConstants*            SetConstants           = nullptr;
    PFun_slSetTagForFrame*          SetTagForFrame         = nullptr;
    PFun_slEvaluateFeature*         EvaluateFeature        = nullptr;
    PFun_slFreeResources*           FreeResources          = nullptr;
    PFun_slDLSSDGetOptimalSettings* GetOptimalSettings     = nullptr;
    PFun_slDLSSDSetOptions*         SetOptions             = nullptr;
    PFN_vkGetDeviceProcAddr         GetDeviceProcAddr      = nullptr;
    SwapchainFunctions              SwapchainFunctions     = {};
    sl::FeatureRequirements         Requirements           = {};
};

// Adds a name to a list of extensions unless it's already there, comparing the text.
// A std::string list keeps a copy; a const char* list keeps the pointer, which must outlive the list's use.
template<typename T>
static void AddOnce(std::vector<T>& names, const char* name)
{
    auto same = [name](const T& other) { return std::string_view(other) == name; };
    if (std::none_of(names.begin(), names.end(), same)) names.emplace_back(name);
}

template<typename SlType, typename GlmType>
static SlType ToSl(const GlmType& m)
{
    SlType r;
    static_assert(sizeof(r) == sizeof(m));
    std::memcpy(&r, &m, sizeof(r));
    return r;
}

template<>
static sl::DLSSMode ToSl(const Streamline::DlssMode& dlssMode)
{
    switch (dlssMode)
    {
        case Streamline::DlssMode::Dlaa             : return sl::DLSSMode::eDLAA;
        case Streamline::DlssMode::Quality          : return sl::DLSSMode::eMaxQuality;
        case Streamline::DlssMode::Balanced         : return sl::DLSSMode::eBalanced;
        case Streamline::DlssMode::Performance      : return sl::DLSSMode::eMaxPerformance;
        case Streamline::DlssMode::UltraPerformance : return sl::DLSSMode::eUltraPerformance;
    }

    return sl::DLSSMode::eOff;
}

template<>
static sl::Boolean ToSl(const bool& m)
{
    return m ? sl::Boolean::eTrue : sl::Boolean::eFalse;
}

template<>
static sl::Extent ToSl(const vk::Extent2D& extent)
{
    sl::Extent r;
    r.top    = ToSl<uint32_t>(0);
    r.left   = ToSl<uint32_t>(0);
    r.width  = ToSl<uint32_t>(extent.width);
    r.height = ToSl<uint32_t>(extent.height);
    return r;
}

template<>
static sl::DLSSDOptions ToSl(const Streamline::DlssFrame& frame)
{
    sl::DLSSDOptions options    = { };
    sl::Extent       extent     = ToSl<sl::Extent>(frame.Output.Extent);
    options.mode                = ToSl<sl::DLSSMode>(frame.Mode);
    options.outputWidth         = ToSl<uint32_t>(extent.width);
    options.outputHeight        = ToSl<uint32_t>(extent.height);
    options.colorBuffersHDR     = ToSl<sl::Boolean>(true);
    options.normalRoughnessMode = sl::DLSSDNormalRoughnessMode::ePacked;
    options.worldToCameraView   = ToSl<sl::float4x4>(frame.WorldToView);
    options.cameraViewToWorld   = ToSl<sl::float4x4>(glm::inverse(frame.WorldToView));
    return options;
}

template<>
static sl::Constants ToSl(const Streamline::DlssFrame& frame)
{
    sl::Constants constants         = { };
    constants.cameraViewToClip      = ToSl<sl::float4x4>(frame.ViewToClip);
    constants.clipToCameraView      = ToSl<sl::float4x4>(glm::inverse(frame.ViewToClip));
    glm::mat4 clipToLensClip        = glm::mat4(1.0f); // Identity Matrix
    constants.clipToLensClip        = ToSl<sl::float4x4>(clipToLensClip);
    glm::mat4 clipToPrevClip        = frame.PrevViewToClip * frame.PrevWorldToView * glm::inverse(frame.WorldToView) * glm::inverse(frame.ViewToClip);
    constants.clipToPrevClip        = ToSl<sl::float4x4>(clipToPrevClip);
    constants.prevClipToClip        = ToSl<sl::float4x4>(glm::inverse(clipToPrevClip));
    constants.jitterOffset          = ToSl<sl::float2>(frame.Jitter);
    constants.mvecScale             = ToSl<sl::float2>(frame.MotionScale);
    constants.cameraPinholeOffset   = ToSl<sl::float2>(glm::vec2(0.0f));
    constants.cameraPos             = ToSl<sl::float3>(frame.CameraPosition);
    constants.cameraUp              = ToSl<sl::float3>(frame.CameraUp);
    constants.cameraRight           = ToSl<sl::float3>(frame.CameraRight);
    constants.cameraFwd             = ToSl<sl::float3>(frame.CameraForward);
    constants.cameraNear            = ToSl<float>(frame.Near);
    constants.cameraFar             = ToSl<float>(frame.Far);
    constants.cameraFOV             = ToSl<float>(frame.FovY);
    constants.cameraAspectRatio     = ToSl<float>(frame.Aspect);
    constants.cameraMotionIncluded  = ToSl<sl::Boolean>(true);
    constants.depthInverted         = ToSl<sl::Boolean>(false);
    constants.motionVectors3D       = ToSl<sl::Boolean>(false);
    constants.motionVectorsJittered = ToSl<sl::Boolean>(false);
    constants.reset                 = ToSl<sl::Boolean>(frame.Reset);
    return constants;
}

template<>
static sl::Resource ToSl(const Streamline::DlssImage& image)
{
    sl::Resource r(sl::ResourceType::eTex2d, ToSl<void*>(static_cast<VkImage>(image.Image)), nullptr, ToSl<void*>(static_cast<VkImageView>(image.View)), ToSl<uint32_t>(image.Layout));
    sl::Extent extent = ToSl<sl::Extent>(image.Extent);
    r.width           = ToSl<uint32_t>(extent.width);
    r.height          = ToSl<uint32_t>(extent.height);
    r.nativeFormat    = ToSl<uint32_t>(image.Format);
    r.mipLevels       = 1;
    r.arrayLayers     = 1;
    r.usage           = ToSl<uint32_t>(image.Usage);
    return r;
}

Streamline::~Streamline() = default;

bool Streamline::SetDevice(VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device, uint32_t queueFamily)
{
    if (!m_Ready) return false;

    sl::AdapterInfo adapter {};
    adapter.vkPhysicalDevice = physicalDevice;

    sl::VulkanInfo info {};
    info.instance            = instance;
    info.physicalDevice      = physicalDevice;
    info.device              = device;
    info.graphicsQueueFamily = queueFamily;
    info.computeQueueFamily  = queueFamily;
    info.graphicsQueueIndex  = 1;
    info.computeQueueIndex   = 1;

    const sl::Result setVulkanInfoResult = m_Api->SetVulkanInfo(info);
    if (setVulkanInfoResult != sl::Result::eOk) { GramError("Streamline: setting vulkan info falied"); return false; }

    const sl::Result featureSupportedResult = m_Api->IsFeatureSupported(sl::kFeatureDLSS_RR, adapter);
    GramInfo("Streamline: DLSS Ray Reconstruction {}", sl::getResultAsStr(featureSupportedResult));

    if (featureSupportedResult == sl::Result::eOk)
    {
        m_Api->GetFeatureFunction(sl::kFeatureDLSS_RR, "slDLSSDGetOptimalSettings", reinterpret_cast<void*&>(m_Api->GetOptimalSettings));
        m_Api->GetFeatureFunction(sl::kFeatureDLSS_RR, "slDLSSDSetOptions",         reinterpret_cast<void*&>(m_Api->SetOptions));

        auto& swapchainFunctions = m_Api->SwapchainFunctions;
        if (!m_Api->GetDeviceProcAddr) { GramError("Streamline: sl.interposer exports no vkGetDeviceProcAddr"); return false; }
        swapchainFunctions.CreateSwapchainKHR    = reinterpret_cast<PFN_vkCreateSwapchainKHR   >(m_Api->GetDeviceProcAddr(device, "vkCreateSwapchainKHR"   ));
        swapchainFunctions.DestroySwapchainKHR   = reinterpret_cast<PFN_vkDestroySwapchainKHR  >(m_Api->GetDeviceProcAddr(device, "vkDestroySwapchainKHR"  ));
        swapchainFunctions.GetSwapchainImagesKHR = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(m_Api->GetDeviceProcAddr(device, "vkGetSwapchainImagesKHR"));
        swapchainFunctions.AcquireNextImageKHR   = reinterpret_cast<PFN_vkAcquireNextImageKHR  >(m_Api->GetDeviceProcAddr(device, "vkAcquireNextImageKHR"  ));
        swapchainFunctions.QueuePresentKHR       = reinterpret_cast<PFN_vkQueuePresentKHR      >(m_Api->GetDeviceProcAddr(device, "vkQueuePresentKHR"      ));
        swapchainFunctions.DeviceWaitIdle        = reinterpret_cast<PFN_vkDeviceWaitIdle       >(m_Api->GetDeviceProcAddr(device, "vkDeviceWaitIdle"       ));

        if (const char* missing = swapchainFunctions.FirstMissing()) GramError("Streamline: the manual hooking has no proxy for {}", missing);
        m_Supported = m_Api->GetOptimalSettings && m_Api->SetOptions && swapchainFunctions.IsComplete();
    }

    return m_Supported;
}

void Streamline::Shutdown()
{
    if (!m_Ready) return;

    const sl::Result shutdownResult = m_Api->Shutdown();
    GramInfo("Streamline: Shutdown {}", sl::getResultAsStr(shutdownResult));

    m_Ready     = false; 
    m_Supported = false;
}

std::optional<vk::Extent2D> Streamline::GetRenderExtent(DlssMode mode, vk::Extent2D output) const
{
    sl::DLSSDOptions options {};
    options.mode = ToSl<sl::DLSSMode>(mode);
    options.outputWidth = output.width;
    options.outputHeight = output.height;

    sl::DLSSDOptimalSettings settings {};
    const sl::Result optimalSettingResult = m_Api->GetOptimalSettings(options, settings);
    if (!m_Supported || optimalSettingResult != sl::Result::eOk) { GramError("Streamline: optimal settings {}", sl::getResultAsStr(optimalSettingResult)); return std::nullopt; }

    return vk::Extent2D { settings.optimalRenderWidth, settings.optimalRenderHeight };
}

Streamline::Streamline(Gram::VulkanRendererSpecification* renderSpec)
    : m_Api(std::make_unique<Api>(renderSpec->m_ProjectWorkspace / L"sl.interposer.dll"))
{
    GramCheckVoid(m_Api && m_Api->Library.IsValid(), "Streamline: library not found");

    m_Api->Init                   = m_Api->Library.FindSymbol<PFun_slInit*>("slInit");
    m_Api->Shutdown               = m_Api->Library.FindSymbol<PFun_slShutdown*>("slShutdown");
    m_Api->GetFeatureRequirements = m_Api->Library.FindSymbol<PFun_slGetFeatureRequirements*>("slGetFeatureRequirements");
    m_Api->SetVulkanInfo          = m_Api->Library.FindSymbol<PFun_slSetVulkanInfo*>("slSetVulkanInfo");
    m_Api->IsFeatureSupported     = m_Api->Library.FindSymbol<PFun_slIsFeatureSupported*>("slIsFeatureSupported");
    m_Api->GetFeatureFunction     = m_Api->Library.FindSymbol<PFun_slGetFeatureFunction*>("slGetFeatureFunction");
    m_Api->GetNewFrameToken       = m_Api->Library.FindSymbol<PFun_slGetNewFrameToken*>("slGetNewFrameToken");
    m_Api->SetConstants           = m_Api->Library.FindSymbol<PFun_slSetConstants*>("slSetConstants");
    m_Api->SetTagForFrame         = m_Api->Library.FindSymbol<PFun_slSetTagForFrame*>("slSetTagForFrame");
    m_Api->EvaluateFeature        = m_Api->Library.FindSymbol<PFun_slEvaluateFeature*>("slEvaluateFeature");
    m_Api->FreeResources          = m_Api->Library.FindSymbol<PFun_slFreeResources*>("slFreeResources");
    m_Api->GetDeviceProcAddr      = m_Api->Library.FindSymbol<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");

    sl::Preferences pref {};
    pref.renderAPI = sl::RenderAPI::eVulkan;
    pref.flags |= sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    const sl::Feature features[] = { sl::kFeatureDLSS_RR };
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = 1;
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = "0.1.0";
    pref.projectId = "499c3ab6-edcb-45c1-8e72-ef8344e06be1";
    pref.showConsole = false;
    pref.logLevel = sl::LogLevel::eVerbose;

    m_Api->LogDirectory = renderSpec->m_ProjectWorkspace.wstring();
    pref.pathToLogsAndData = m_Api->LogDirectory.c_str();

    const sl::Result initResult = m_Api->Init(pref, sl::kSDKVersion);
    if (initResult != sl::Result::eOk) { GramError("Streamline: initialization failed {}", sl::getResultAsStr(initResult)); return; }

    const sl::Result featResult = m_Api->GetFeatureRequirements(sl::kFeatureDLSS_RR, m_Api->Requirements);
    if (featResult != sl::Result::eOk) { GramError("Streamline: feature requirements unknown {}", sl::getResultAsStr(featResult)); return; }

    bool hardwareSchedulingRequired = m_Api->Requirements.flags & sl::FeatureRequirementFlags::eHardwareSchedulingRequired;
    bool vsyncOffRequired           = m_Api->Requirements.flags & sl::FeatureRequirementFlags::eVSyncOffRequired;
    bool vulkanSupported            = m_Api->Requirements.flags & sl::FeatureRequirementFlags::eVulkanSupported;
    GramInfo("Streamline: hardware scheduling required: {}", hardwareSchedulingRequired);
    GramInfo("Streamline: V-Sync off required: {}", vsyncOffRequired);
    GramInfo("Streamline: Vulkan supported: {}", vulkanSupported);

    for (uint32_t index = 0; index < m_Api->Requirements.vkNumInstanceExtensions; index++)
    {
        GramInfo("Streamline: Vulkan Instance Extension {}", m_Api->Requirements.vkInstanceExtensions[index]);

        const char* name = m_Api->Requirements.vkInstanceExtensions[index];
        AddOnce(renderSpec->m_ExtensionLayers, name);
    }

    for (uint32_t index = 0; index < m_Api->Requirements.vkNumDeviceExtensions; index++)
    {
        GramInfo("Streamline: Vulkan Device Extension {}", m_Api->Requirements.vkDeviceExtensions[index]);

        const char* name = m_Api->Requirements.vkDeviceExtensions[index];   // Streamline's memory: valid while it's loaded
        if (std::strcmp(name, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) == 0 ||
            std::strcmp(name, VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) == 0) continue;   // core in 1.2: the feature
        
        // VK_KHR_present_wait needs VK_KHR_present_id enabled too (VUID-vkCreateDevice-ppEnabledExtensionNames-01387),
        // which Streamline doesn't list.
        if (std::strcmp(name, VK_KHR_PRESENT_WAIT_EXTENSION_NAME) == 0)
            AddOnce(renderSpec->m_OptionalDeviceExtensions, VK_KHR_PRESENT_ID_EXTENSION_NAME);
        AddOnce(renderSpec->m_OptionalDeviceExtensions, name);
    }

    for (uint32_t index = 0; index < m_Api->Requirements.vkNumFeatures12; index++)
    {
        GramInfo("Streamline: Vulkan 1.2 Feature {}", m_Api->Requirements.vkFeatures12[index]);
    }

    for (uint32_t index = 0; index < m_Api->Requirements.vkNumFeatures13; index++)
    {
        GramInfo("Streamline: Vulkan 1.3 Feature {}", m_Api->Requirements.vkFeatures13[index]);
    }

    renderSpec->m_ExtraFeatures12 = std::bit_cast<vk::PhysicalDeviceVulkan12Features>(
    sl::getVkPhysicalDeviceVulkan12Features(m_Api->Requirements.vkNumFeatures12, m_Api->Requirements.vkFeatures12));
    renderSpec->m_ExtraFeatures13 = std::bit_cast<vk::PhysicalDeviceVulkan13Features>(
    sl::getVkPhysicalDeviceVulkan13Features(m_Api->Requirements.vkNumFeatures13, m_Api->Requirements.vkFeatures13));

    // sl.common creates a VkPrivateDataSlot without listing privateData in vkFeatures13
    // (VUID-vkCreatePrivateDataSlot-privateData-04564). Mandatory in Vulkan 1.3: every device has it.
    renderSpec->m_ExtraFeatures13.privateData = vk::True;

    GramInfo("Streamline: Vulkan Graphics Queues {}", m_Api->Requirements.vkNumGraphicsQueuesRequired);
    GramInfo("Streamline: Vulkan Compute Queues {}",  m_Api->Requirements.vkNumComputeQueuesRequired);
    GramInfo("Streamline: Driver Version Detected: {}.{}.{}, Required: {}.{}.{}",
        m_Api->Requirements.driverVersionDetected.major, m_Api->Requirements.driverVersionDetected.minor, m_Api->Requirements.driverVersionDetected.build,
        m_Api->Requirements.driverVersionRequired.major, m_Api->Requirements.driverVersionRequired.minor, m_Api->Requirements.driverVersionRequired.build
    );

    m_Ready = true;
}

// One viewport (0). With manual hooking every resource is tagged for this frame only (eValidUntilEvaluate), in the
// layout DlssRRPass left it in; the matrices go from glm's column vectors to Streamline's row vectors by a plain copy.
bool Streamline::Evaluate(vk::CommandBuffer cmd, const DlssFrame& frame)
{
    if (!m_Supported) return false;
    const sl::ViewportHandle viewport { 0u };

    sl::FrameToken* token = nullptr;
    const sl::Result tokenResult = m_Api->GetNewFrameToken(token, &frame.FrameIndex);
    if (tokenResult != sl::Result::eOk) { GramError("Streamline: token retrieval {}", sl::getResultAsStr(tokenResult)); return false; }

    const sl::Result optionsResult = m_Api->SetOptions(viewport, ToSl<sl::DLSSDOptions>(frame));
    if (optionsResult != sl::Result::eOk) { GramError("Streamline: set options {}", sl::getResultAsStr(optionsResult)); return false; }

    const sl::Result constantsResult = m_Api->SetConstants(ToSl<sl::Constants>(frame), *token, viewport);
    if (constantsResult != sl::Result::eOk) { GramError("Streamline: set constants {}", sl::getResultAsStr(constantsResult)); return false; }

    sl::Resource resources[] = {
        ToSl<sl::Resource>(frame.Color),
        ToSl<sl::Resource>(frame.Output),
        ToSl<sl::Resource>(frame.Depth),
        ToSl<sl::Resource>(frame.Motion),
        ToSl<sl::Resource>(frame.DiffuseAlbedo),
        ToSl<sl::Resource>(frame.SpecularAlbedo),
        ToSl<sl::Resource>(frame.NormalRoughness),
    };

    const sl::Extent input  = ToSl<sl::Extent>(frame.Color.Extent);
    const sl::Extent output = ToSl<sl::Extent>(frame.Output.Extent);
    const sl::ResourceTag tags[] =
    {
        { &resources[0], sl::kBufferTypeScalingInputColor,  sl::ResourceLifecycle::eValidUntilEvaluate, &input  },
        { &resources[1], sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &output },
        { &resources[2], sl::kBufferTypeLinearDepth,        sl::ResourceLifecycle::eValidUntilEvaluate, &input  },
        { &resources[3], sl::kBufferTypeMotionVectors,      sl::ResourceLifecycle::eValidUntilEvaluate, &input  },
        { &resources[4], sl::kBufferTypeAlbedo,             sl::ResourceLifecycle::eValidUntilEvaluate, &input  },
        { &resources[5], sl::kBufferTypeSpecularAlbedo,     sl::ResourceLifecycle::eValidUntilEvaluate, &input  },
        { &resources[6], sl::kBufferTypeNormalRoughness,    sl::ResourceLifecycle::eValidUntilEvaluate, &input  }
    };

    const sl::Result tagForFrameResult = m_Api->SetTagForFrame(*token, viewport, tags, static_cast<uint32_t>(std::size(tags)), ToSl<sl::CommandBuffer*>(static_cast<VkCommandBuffer>(cmd)));
    if (tagForFrameResult != sl::Result::eOk) { GramError("Streamline: frame tag {}", sl::getResultAsStr(tagForFrameResult)); return false; }

    const sl::BaseStructure* inputs[] = { &viewport };
    const sl::Result evaluateResult = m_Api->EvaluateFeature(sl::kFeatureDLSS_RR, *token, inputs, 1, ToSl<sl::CommandBuffer*>(static_cast<VkCommandBuffer>(cmd)));
    if (evaluateResult != sl::Result::eOk) { GramError("Streamline: evaluate feature {}", sl::getResultAsStr(evaluateResult)); return false; }

    return true;
}

void Streamline::FreeResources()
{
    if (!m_Supported) return;

    const sl::Result freeResult = m_Api->FreeResources(sl::kFeatureDLSS_RR, sl::ViewportHandle { 0u });
    if (freeResult != sl::Result::eOk) { GramError("Streamline: free resources {}", sl::getResultAsStr(freeResult)); return; }
}

const SwapchainFunctions& Streamline::GetSwapchainFunctions() const
{
    return m_Api->SwapchainFunctions;
}

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_DLSS_ENABLED

