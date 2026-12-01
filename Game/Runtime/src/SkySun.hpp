#pragma once

#include "Gram/Renderer/VulkanImage.hpp"

#ifdef GRAM_VULKAN_RENDERER

// The sun of an HDR sky, taken out of it as a directional light. In a clear sky's environment map nearly all of
// the light is in a disc a few pixels wide (the autumn field's: 4.2 of the 5.1 W/m2 a horizontal floor gets), and a
// path tracer that only finds it by chance renders it as scattered fireflies that take thousands of frames to settle.
// As a light it's asked directly at every diffuse hit (the shader's sun), and the pixels it was are painted over
// with the sky around them, so nothing counts it twice.
struct SkySun
{
    bool      Found      = false;
    glm::vec3 Direction  = {};     // where its light travels (normalized): towards the sun is -Direction
    glm::vec3 Irradiance = {};     // W/m2 on a surface facing it: the disc's radiance times each pixel's solid angle
    float     Angle      = 0.0f;   // degrees, the disc's diameter (the energy-weighted spread, the glow included)
    uint32_t  Pixels     = 0;      // how many were taken out
};

// The brightest pixel and every pixel connected to it over the threshold (100 times the median of the upper
// hemisphere, a clear sky's ~0.18 -> ~18): one region, so another bright spot isn't merged in. The pixels' directions
// use the shader's mapping (DirToSphericalUV): u = atan2(z, x) / 2pi + 0.5, v = acos(y) / pi, the top row first.
SkySun ExtractSun(Gram::VulkanImage::FloatPixels& sky);

#endif // #ifdef GRAM_VULKAN_RENDERER
