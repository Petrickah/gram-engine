#include "SkySun.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

#ifdef GRAM_VULKAN_RENDERER

static float Luminance(const glm::vec4& c) { return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b; }

SkySun ExtractSun(Gram::VulkanImage::FloatPixels& sky)
{
    constexpr float pi = std::numbers::pi_v<float>;
    const uint32_t  W  = sky.Width, H = sky.Height;
    if (W == 0 || H == 0 || sky.Pixels.size() != static_cast<size_t>(W) * H) return {};

    const auto at = [&](uint32_t x, uint32_t y) -> glm::vec4& { return sky.Pixels[static_cast<size_t>(y) * W + x]; };

    // The pixel's centre as a direction, the inverse of the shader's DirToSphericalUV, and its solid angle:
    // an equirectangular pixel spans 2pi/W in longitude and pi/H in latitude, shrunk by sin(theta) near the poles.
    const auto direction = [&](uint32_t x, uint32_t y)
    {
        const float phi   = ((static_cast<float>(x) + 0.5f) / static_cast<float>(W) - 0.5f) * 2.0f * pi;
        const float theta = ((static_cast<float>(y) + 0.5f) / static_cast<float>(H)) * pi;
        return glm::vec3(std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi));
    };
    const auto solidAngle = [&](uint32_t y)
    {
        const float theta = ((static_cast<float>(y) + 0.5f) / static_cast<float>(H)) * pi;
        return (2.0f * pi / static_cast<float>(W)) * (pi / static_cast<float>(H)) * std::sin(theta);
    };

    // The threshold, from the upper hemisphere's median: what a clear sky is, whatever the file's overall scale.
    std::vector<float> upper;
    upper.reserve(static_cast<size_t>(W) * (H / 2));
    for (uint32_t y = 0; y < H / 2; y++) for (uint32_t x = 0; x < W; x++) upper.push_back(Luminance(at(x, y)));
    std::nth_element(upper.begin(), upper.begin() + upper.size() / 2, upper.end());
    const float threshold = std::max(100.0f * upper[upper.size() / 2], 1.0f);

    // The brightest pixel: the sun's centre, if it's above the threshold at all (an overcast sky has no sun).
    size_t brightest = 0;
    for (size_t i = 0; i < sky.Pixels.size(); i++) if (Luminance(sky.Pixels[i]) > Luminance(sky.Pixels[brightest])) brightest = i;
    if (Luminance(sky.Pixels[brightest]) <= threshold) return {};

    // Flood fill from it over the pixels above the threshold (wrapping around in longitude), noting the pixels
    // just outside: their average is what the sun's pixels become.
    std::vector<uint8_t>  state(sky.Pixels.size(), 0);   // 0 unseen, 1 the sun, 2 the ring around it
    std::vector<uint32_t> stack { static_cast<uint32_t>(brightest) };
    std::vector<uint32_t> sun;
    glm::dvec3 ringSum(0.0);
    uint32_t   ringCount = 0;
    state[brightest] = 1;
    while (!stack.empty())
    {
        const uint32_t i = stack.back();
        stack.pop_back();
        sun.push_back(i);

        const uint32_t x = i % W, y = i / W;
        const uint32_t neighbours[4] { y * W + (x + 1) % W, y * W + (x + W - 1) % W, y > 0 ? i - W : i, y + 1 < H ? i + W : i };
        for (uint32_t n : neighbours)
        {
            if (state[n] != 0) continue;
            if (Luminance(sky.Pixels[n]) > threshold) { state[n] = 1; stack.push_back(n); }
            else                                      { state[n] = 2; ringSum += glm::dvec3(sky.Pixels[n]); ringCount++; }
        }
    }

    // What the disc gives a surface facing it, and where it is: the luminance-weighted mean direction.
    glm::dvec3 irradiance(0.0), weighted(0.0);
    for (uint32_t i : sun)
    {
        const uint32_t x = i % W, y = i / W;
        const double   dw = solidAngle(y);
        irradiance += glm::dvec3(sky.Pixels[i]) * dw;
        weighted   += glm::dvec3(direction(x, y)) * (static_cast<double>(Luminance(sky.Pixels[i])) * dw);
    }
    const glm::vec3 centre = glm::normalize(glm::vec3(weighted));

    // Its size: the energy-weighted RMS angle from the centre. A uniform disc of radius r has an RMS of r / sqrt(2).
    double sumSq = 0.0, sumW = 0.0;
    for (uint32_t i : sun)
    {
        const uint32_t x = i % W, y = i / W;
        const double   w     = static_cast<double>(Luminance(sky.Pixels[i])) * solidAngle(y);
        const double   angle = std::acos(std::clamp(static_cast<double>(glm::dot(direction(x, y), centre)), -1.0, 1.0));
        sumSq += w * angle * angle;
        sumW  += w;
    }
    const double radius = std::sqrt(2.0) * std::sqrt(sumSq / std::max(sumW, 1e-12));

    // Painted over with the sky around it, so a ray that finds the disc by chance doesn't add the sun again.
    const glm::vec4 fill = ringCount > 0 ? glm::vec4(glm::vec3(ringSum / static_cast<double>(ringCount)), 1.0f) : glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    for (uint32_t i : sun) sky.Pixels[i] = fill;

    return SkySun {
        .Found      = true,
        .Direction  = -centre,
        .Irradiance = glm::vec3(irradiance),
        .Angle      = static_cast<float>(glm::degrees(2.0 * radius)),
        .Pixels     = static_cast<uint32_t>(sun.size()),
    };
}

#endif // #ifdef GRAM_VULKAN_RENDERER
