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

    DynamicLibrary                 Library;
    std::wstring                   LogDirectory;   // pathToLogsAndData points into it
    PFun_slInit*                   Init                   = nullptr;
    PFun_slShutdown*               Shutdown               = nullptr;
    PFun_slGetFeatureRequirements* GetFeatureRequirements = nullptr;
    PFun_slSetVulkanInfo*          SetVulkanInfo          = nullptr;
    PFun_slIsFeatureSupported*     IsFeatureSupported     = nullptr;
    PFun_slGetFeatureFunction*     GetFeatureFunction     = nullptr;
    sl::FeatureRequirements        Requirements {};
};

// Adds a name to a list of extensions unless it's already there, comparing the text.
// A std::string list keeps a copy; a const char* list keeps the pointer, which must outlive the list's use.
template<typename T>
static void AddOnce(std::vector<T>& names, const char* name)
{
    auto same = [name](const T& other) { return std::string_view(other) == name; };
    if (std::none_of(names.begin(), names.end(), same)) names.emplace_back(name);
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

    m_Supported = featureSupportedResult == sl::Result::eOk;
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

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_DLSS_ENABLED

