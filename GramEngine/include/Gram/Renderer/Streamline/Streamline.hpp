#pragma once

#ifdef GRAM_DLSS_ENABLED
GRAM_NAMESPACE_BEGIN

class Streamline: public Gram::UniqueObject
{
public:
    explicit Streamline(Gram::VulkanRendererSpecification* renderSpec);
    ~Streamline();

    bool IsReady() const { return m_Ready; }
    bool IsSupported() const { return m_Supported; }

    // After the device exists: gives it to Streamline, then asks whether DLSS Ray Reconstruction runs on it.
    bool SetDevice(VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device, uint32_t queueFamily);
    // Before the device is destroyed (Streamline frees what it made on it).
    void Shutdown();

private:
    struct Api;
    std::unique_ptr<Api> m_Api;
    bool                 m_Supported = false;
    bool                 m_Ready     = false;
};

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_DLSS_ENABLED