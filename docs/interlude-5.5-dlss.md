# Interlude 5.5 — DLSS Ray Reconstruction (Task 5.8, plan, 2026-12-09)

DLSS Ray Reconstruction (RR) denoises and upscales in one pass, over time: it takes the noisy 1-spp image at a lower resolution, plus the guides and the motion, and returns the clean image at the screen's resolution. Task 5.13 left the alternative at its best: OIDN between two temporal passes, 30.6 FPS on the dragon's orbit, still blotchy in motion. RR is measured against that, on the same recordings and captures. NVIDIA only, through NVIDIA's Streamline SDK on Vulkan. OIDN and the temporal passes stay for every other GPU.

Who writes what: the user writes the integration (Streamline's initialization, the engine's Vulkan changes, the shaders' new outputs, the pass); Claude writes the plumbing (the dependency, this plan, the measurements).

## What Streamline is

- **The SDK:** Streamline 2.14.16 (2026-10-16), from [NVIDIA-RTX/Streamline](https://github.com/NVIDIA-RTX/Streamline). Its own code is MIT. The DLSS DLLs are under NVIDIA's *RTX SDKs License* (`bin/x64/nvngx_dlss.license.txt` in the archive).
- **What the license allows:** distributing them only inside an application, never on their own (2.b, 3.b), and never under an open source license (3.e). So they stay out of this repository: CMake downloads them from NVIDIA.
- **Shipping DLSS in a release** would also need NVIDIA's marks in the credits or about box (exhibit 7.1.b). Today `make_release.py` doesn't ship the DLLs.
- **The docs in the archive:** `ProgrammingGuide.md`, `ProgrammingGuideDLSS_RR.md`, `ProgrammingGuideManualHooking.md`, unpacked next to the headers. The guides have mistakes: `kBufferTypeMvec` for `kBufferTypeMotionVectors`, `engineType` for `engine`, mismatched types in the samples. **The headers are the reference.**

## The plumbing (done, Claude)

- **`GramEngine/CMakeLists.txt`, option `GRAM_DLSS`** (ON; Windows with MSVC only):
  - **The download:** the release archive (276 MB) is fetched once into `build/downloads/` (git-ignored, shared by every build folder) and checked by SHA-256.
  - **What's unpacked**, into `<build dir>/_deps/streamline-2.14.16/`: only `include/`, the programming guides, the licenses and four DLLs.
  - **The DLLs:** `sl.interposer.dll` (the API), `sl.common.dll`, `sl.dlss_d.dll` (the RR plugin) and `nvngx_dlssd.dll` (the RR model, 48 MB), copied next to the executable like OIDN's.
- **`GramRenderer`** gets the include folder and `GRAM_DLSS_ENABLED`.
- **Nothing is linked.** The code loads `sl.interposer.dll` with `LoadLibraryW` and takes the `sl*` functions through `GetProcAddress`, typed with `sl_core_api.h`'s `PFun_slInit`, `PFun_slSetVulkanInfo` and the others. Linking `sl.interposer.lib` would also bring its own `vkCreateInstance` and the rest, which could shadow the Vulkan loader's.
- **The feature's functions** (`slDLSSDGetOptimalSettings`, `slDLSSDSetOptions`) come from `slGetFeatureFunction(sl::kFeatureDLSS_RR, "…", fn)`, and only after `slSetVulkanInfo` (`sl.h`, `SL_FEATURE_FUN_IMPORT`).

## Steps (the user's)

### 1. Streamline up, before Vulkan

The gate: until `slIsFeatureSupported` says yes on the RTX, nothing else is worth writing.

1. **`slInit(pref, sl::kSDKVersion)`, before `vkCreateInstance`.** The `sl::Preferences` fields:
   - `featuresToLoad = { sl::kFeatureDLSS_RR }`, `numFeaturesToLoad = 1`;
   - `renderAPI = sl::RenderAPI::eVulkan` (`sl_device_wrappers.h`);
   - `flags |= sl::PreferenceFlag::eUseManualHooking | eUseFrameBasedResourceTagging`. Manual hooking: we create the instance and device ourselves, through `vulkan.hpp` and the loader.
   - `engine = sl::EngineType::eCustom`, `engineVersion = "0.1.0"`, `projectId` = a GUID of our own.
   - `pathToLogsAndData`, `logLevel` and `showConsole` while developing.
2. **`slGetFeatureRequirements(sl::kFeatureDLSS_RR, reqs)`** lists what the instance and the device need:
   - `reqs.instanceExtensions` and `reqs.deviceExtensions`;
   - `reqs.features12` and `reqs.features13` (`sl_helpers_vk.h`: `getVkPhysicalDeviceVulkan12Features` and `13`);
   - `numGraphicsQueuesRequired` and `numComputeQueuesRequired`: queues Streamline uses, **after ours** in the same families;
   - `reqs.flags & sl::FeatureRequirementFlags::eVulkanSupported`.

   `VulkanInstance` and `VulkanDevice` need a way to receive these (their specs, like `m_OptionalDeviceExtensions`).
3. **`slSetVulkanInfo`** once the device exists. `sl::VulkanInfo`: `instance`, `physicalDevice`, `device`, `graphicsQueueFamily` and `graphicsQueueIndex`, `computeQueueFamily` and `computeQueueIndex` (where Streamline's queues start).
4. **`slIsFeatureSupported(sl::kFeatureDLSS_RR, adapterInfo)`** with the `VkPhysicalDevice`. Log the result.
5. **`slShutdown()`** before the device and the instance are destroyed.

**The risk:** developers on NVIDIA's forum report that NGX disables DLSS without an `applicationId` from NVIDIA, and that RR shows as unavailable under a temporary identity. The guide only says that without one, `engine` and `engineVersion` are required. If step 1 fails there, the way on is NVIDIA's developer program (an application ID), not code.

### 2. The scene's inputs

| Streamline buffer | Here | To do |
|---|---|---|
| `kBufferTypeScalingInputColor`: the noisy color, linear HDR, at the render resolution | the ray tracer's color | nothing |
| `kBufferTypeLinearDepth` (49) | `depth`, metres along the camera's axis | nothing |
| `kBufferTypeMotionVectors` (1): dense, camera and objects | `motion`, in pixels, `pixel + 0.5 - previous pixel` | `Constants::mvecScale`. Streamline wants current → previous: probably `{-1/width, -1/height}`, to check against the guide |
| `kBufferTypeNormalRoughness` (14): shading normal, world or view space, roughness in alpha | the `normal` guide | linear roughness in alpha, `normalRoughnessMode = ePacked` |
| `kBufferTypeAlbedo` (7): diffuse albedo, linear | the `albedo` guide | the diffuse part alone (metal has none) |
| `kBufferTypeSpecularAlbedo` (8) | — | the guide's EnvBRDFApprox (`ProgrammingGuideDLSS_RR.md`) |
| `kBufferTypeSpecularHitDistance` (42) | — | the distance to the first specular bounce's hit, plus `worldToCameraView` and `cameraViewToWorld` in the options |
| `kBufferTypeScalingOutputColor` | — | a new image at the screen's resolution |

- **The guides for RR are the first hit's**, like `TransparentGuides` for the pane: a per-frame, clean value.
- **The jitter.** Today every ray picks a random point in its pixel. RR needs one offset per frame for the whole image (a Halton(2,3) sequence), given as `Constants::jitterOffset` in pixels, with no jitter in the projection matrices. At 1 spp, `CalculateRay` takes the frame's offset instead of a random one.

### 3. The pass

`DlssRRPass` replaces, on the RR path, Accumulate, `TemporalBefore`, Denoise, Temporal, Resample and Sharpen. ToneMapping stays after it, since RR takes HDR (`colorBuffersHDR = eTrue`). Each frame:

1. `slGetNewFrameToken(token, &frameIndex)`;
2. `slSetConstants(consts, *token, viewport)`, early in the frame:
   - `cameraViewToClip`, `clipToCameraView`, `clipToPrevClip`, `prevClipToClip`: row-major, without the jitter (`sl_matrix_helpers.h`);
   - `jitterOffset` and `mvecScale`;
   - `cameraPos`, `cameraFwd`, `cameraUp`, `cameraRight`;
   - `cameraNear`, `cameraFar`, `cameraFOV` (radians), `cameraAspectRatio`;
   - `depthInverted = eFalse`, `cameraMotionIncluded = eTrue`, `motionVectors3D = eFalse`, `motionVectorsJittered` as the motion is written;
   - `reset = eTrue` on a cut (a new scene, a teleport).
3. `slDLSSDSetOptions(viewport, options)`:
   - `mode` (`sl::DLSSMode`), `outputWidth` and `outputHeight`;
   - `normalRoughnessMode = ePacked`;
   - `worldToCameraView` and `cameraViewToWorld`.

   The render resolution comes from `slDLSSDGetOptimalSettings(options, settings)` (`renderWidth`, `renderHeight`) and replaces the ray tracer's render scale on this path. A change of resolution reinitializes the denoiser.
4. `slSetTagForFrame(*token, viewport, tags, count, cmd)`. For each image, an `sl::ResourceTag { &resource, bufferType, sl::ResourceLifecycle::eValidUntilEvaluate }`, where `sl::Resource` is `{ sl::ResourceType::eTex2d, VkImage, VkDeviceMemory or null, VkImageView, the current VkImageLayout, width, height, VkFormat, mips, layers, 0, flags, usage }`. The layout has to be the one the image is really in: `VulkanImage::State` knows it.
5. `slEvaluateFeature(sl::kFeatureDLSS_RR, *token, inputs = { &viewport }, 1, cmd)`. After it, Streamline has changed the command buffer's state: the next pass binds everything again (each pass does already).

In the panel: a *Denoiser* combo (OIDN + Temporal, DLSS RR) and RR's quality mode. In the benchmark settings: `denoiser: dlss-rr <mode>`.

### 4. Measured

The same as Task 5.13 (`benchmarks/5.13-order/`):
- `cornell-box-dragon` on the orbit, 1080p output, 5–10 s recordings and their last frame;
- RR in Quality, Balanced and Performance;
- a 4096-spp reference capture for the still image.

Done when the blotches are gone in motion without trails (the Interlude's goal), with the frame time next to `Both`'s 32.7 ms.
