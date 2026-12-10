#pragma once

#include "Gram/Renderer/VulkanDevice.hpp"

#include <unordered_map>

#ifdef GRAM_VULKAN_RENDERER
GRAM_NAMESPACE_BEGIN

class VulkanProfiler : private UniqueObject
{
public:
    struct Timing { std::string Name; float Ms = 0.0f; };

    // One query pool per frame in flight, 2 timestamps (start, end) per scope, at most MaxScopes scopes.
    static constexpr uint32_t MaxScopes = 32;
    bool Create(VulkanDevice& device);   // false when the queue can't write timestamps

    // At the start of a frame's recording, after VulkanFrame::Begin waited for this slot's fence: reads the
    // times this slot recorded last time (its GPU work is done), then resets its pool in `cmd`.
    void BeginFrame(vk::CommandBuffer cmd, uint32_t frameIndex);

    // Around one pass's Record: a timestamp before, one after.
    void Begin(vk::CommandBuffer cmd, const char* name);
    void End  (vk::CommandBuffer cmd);

    const std::vector<Timing>& GetTimings()      const { return m_Timings;      }   // the last frame read back, smoothed
    const std::vector<Timing>& GetFrameTimings() const { return m_FrameTimings; }   // the same frame, raw: for recordings

private:
    float Smooth(const std::string& name, float ms);   // the name's smoothed time, with ms in it

    vk::Device m_Device = {};
    float      m_Period = 0.0f;   // ns per tick
    bool       m_Valid  = false;  // Create succeeded: timestamps are supported

    // One pool per frame in flight, and the names of the scopes it recorded the last time that slot ran:
    // names[i] goes with queries 2i (start) and 2i + 1 (end).
    std::array<vk::UniqueQueryPool, vkMaxFramesInFlight>      m_Pools;
    std::array<std::vector<std::string>, vkMaxFramesInFlight> m_Names;

    uint32_t m_Frame = 0;   // the slot being recorded now
    uint32_t m_Query = 0;   // the next free query in it

    std::vector<Timing> m_Timings;        // the passes of the last frame read back, in their order
    std::unordered_map<std::string, float> m_History;   // every pass measured, smoothed: kept while its chain is off
    std::vector<Timing> m_FrameTimings;   // empty when nothing was read back this frame
};

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_VULKAN_RENDERER