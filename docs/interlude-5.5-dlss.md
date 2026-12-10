# Interlude 5.5 — DLSS Ray Reconstruction (Task 5.8, plan, 2026-12-09)

**Where it is (2026-12-10):**

| Step | State |
|---|---|
| 1. Streamline up | Done: RR supported on the RTX, without an NVIDIA application ID |
| 2. The scene's inputs | Done 2026-12-10: RR's guides and one jitter per frame, checked by eye |
| 3. `DlssRRPass` | Done 2026-12-10: RR draws, from its first frame |
| 3e. The manual hooking's swapchain proxies | Done 2026-12-10: the crash on exit after an RR run is gone |
| 4. Measurements | Done 2026-12-10: RR Quality 89.6 FPS, Ultra Performance 176, against `Both`'s 29.2; no trails in the last frames |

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
   - `reqs.vkInstanceExtensions` and `reqs.vkDeviceExtensions` (with their `vkNum…` counts);
   - `reqs.vkFeatures12` and `reqs.vkFeatures13`, feature names (`sl_helpers_vk.h`: `getVkPhysicalDeviceVulkan12Features` and `13` turn them into the structs);
   - `vkNumGraphicsQueuesRequired` and `vkNumComputeQueuesRequired`: queues Streamline uses, **after ours** in the same families;
   - `reqs.flags & sl::FeatureRequirementFlags::eVulkanSupported`.

   `VulkanInstance` and `VulkanDevice` need a way to receive these (their specs, like `m_OptionalDeviceExtensions`).
3. **`slSetVulkanInfo`** once the device exists. `sl::VulkanInfo`: `instance`, `physicalDevice`, `device`, `graphicsQueueFamily` and `graphicsQueueIndex`, `computeQueueFamily` and `computeQueueIndex` (where Streamline's queues start).
4. **`slIsFeatureSupported(sl::kFeatureDLSS_RR, adapterInfo)`** with the `VkPhysicalDevice`. Log the result.
5. **`slShutdown()`** before the device and the instance are destroyed.

**The risk:** developers on NVIDIA's forum report that NGX disables DLSS without an `applicationId` from NVIDIA, and that RR shows as unavailable under a temporary identity. The guide only says that without one, `engine` and `engineVersion` are required. If step 1 fails there, the way on is NVIDIA's developer program (an application ID), not code.

**Done 2026-12-09: `slIsFeatureSupported` returns `eOk` on the RTX 5060 Ti (driver 610.88), without an application ID.** NGX maps `eCustom` engines to a generic CMS ID (`sl.log`: `MapProjectId: Found cms id 876232c for engine: custom`), denial value 0, and loads `nvngx_dlssd.dll` 310.9.16. What was written and learned:

- **The code:** `Gram::Streamline` (`GramEngine/…/Renderer/Streamline/Streamline.hpp/.cpp`), a member of `VulkanRenderer` declared before `m_VulkanInstance`, so `slInit` runs first and can still write into the spec. The `sl::` types stay in the `.cpp` (`struct Streamline::Api` behind a `std::unique_ptr`), so the header needs no Streamline include. `SetDevice` (after the device: `slSetVulkanInfo`, then `slIsFeatureSupported`) at the top of the renderer's constructor body; `Shutdown` in a new `~VulkanRenderer`, after a `waitIdle`, since the members are destroyed after its body and the device must still exist.
- **RR's requirements on this machine:**
  - instance extensions: `VK_KHR_external_semaphore_capabilities`, `VK_KHR_get_physical_device_properties2`, `VK_KHR_external_memory_capabilities` (core in 1.1, added to `m_ExtensionLayers` anyway);
  - device extensions: `VK_KHR_push_descriptor`, `VK_NVX_binary_import`, `VK_NVX_image_view_handle`, added to `m_OptionalDeviceExtensions`. Also `VK_KHR_buffer_device_address` and `VK_EXT_buffer_device_address`, both skipped: core in 1.2 (the feature), and the EXT one may not be enabled with the other (VUID-VkDeviceCreateInfo-ppEnabledExtensionNames-03328);
  - 1.2 features `timelineSemaphore`, `descriptorIndexing`, `bufferDeviceAddress`, none in 1.3: the new `m_ExtraFeatures12`/`13` of `VulkanRendererSpecification`, the base `VulkanDevice::CreateLogicalDevice` starts `features12`/`features13` from (`features12` is now always chained);
  - **`privateData` (1.3) too, though Streamline doesn't list it:** `sl.common` creates a `VkPrivateDataSlot` (VUID-vkCreatePrivateDataSlot-privateData-04564). Mandatory in 1.3, so always enabled;
  - **no extra queues** (0 graphics, 0 compute): `VulkanInfo`'s queue indexes are 1, where they would start, and unused;
  - no hardware scheduling, no V-Sync off; driver 527.64 at least.
- **The pitfall:** the device extensions' names are Streamline's pointers, valid while the DLL is loaded. A `std::string` copy's `c_str()` dangled, and the device was given garbage names. `AddOnce` compares text through `std::string_view`, for both the `std::string` and the `const char*` lists.
- **Harmless in the logs:** `NvLowLatencyVk.dll … is NOT correctly signed` (Reflex, through `sl.pcl`: the file isn't there; RR doesn't need it); `Hook sl.common:Vulkan:CmdBindPipeline … is NOT supported` (manual hooking: Streamline can't restore the command buffer's state after `slEvaluateFeature`, each pass binds its own again); NGX's list of missing `nvngx_*.dll` modules (every feature it knows; only `dlssd` matters). Streamline prefers the plugins the driver keeps in `C:\ProgramData\NVIDIA\NGX\models\` (same version) to ours.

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

**What step 2 did (done 2026-12-10).** In the shaders (the user) and `RayTracingScene` (Claude: the uniform's fields, the `specular_albedo` output, Halton in `UpdateParams`, the panel's *DLSS Ray Reconstruction* header with *RR guides*, *One jitter per frame* and *Show*) (`ProgrammingGuideDLSS_RR.md` §4.1–4.2):

1. **`RayTracing.pass.ron`:**
   - `guides` (U32): 0 = OIDN's guides, as now; 1 = RR's;
   - `jitter` (Vec2, pixels from the pixel's centre, in [-0.5, 0.5]) and `fixed_jitter` (U32);
   - a new output `specular_albedo` (`Rgba16f`), created and bound by `RayTracingScene` like the others.

   Every new field is 0 by default, so the OIDN path doesn't change.
2. **`RayColor`'s guides with `guides == 1`**, in the `!smoothGlass` branch (and mixed by `share` in `TransparentGuides`):
   - diffuse albedo: `mat.Albedo * (1 - mat.Metallic) * (1 - mat.Transmission)`;
   - specular albedo: `EnvBRDFApprox2(lerp(0.04, mat.Albedo, mat.Metallic), mat.Roughness * mat.Roughness, dot(N, V))`, copied from the guide's §4.2.1 (its `**return**` is a markdown slip);
   - the normal normalized, in world space, with `mat.Roughness` in alpha: ours is already the "linear" roughness NVIDIA means (squared only for GGX). `normalRoughnessMode = ePacked` at step 3.

   New `out` parameters: `firstSpecular` and `firstRoughness`. Through smooth glass, the surface behind, as now.
3. **No average over frames** with `guides == 1`: `RayGen` writes the guides as they are, without the `lerp` on `AccumulatedFrames`. RR accumulates itself.
4. **The jitter:** `CalculateRay` takes `Params.Jitter + 0.5` when `fixed_jitter`, else the random point. The values come from `RayTracingScene`'s `Fill`, `Halton(i, 2) - 0.5` and `Halton(i, 3) - 0.5` with `i = frameIndex % 32 + 1`; the same offset goes into `Constants::jitterOffset` at step 3. `PrimaryHit` stays at the pixel's centre, so depth and motion carry no jitter (`motionVectorsJittered = eFalse`).
5. **Unchanged:**
   - the color (`result`);
   - the depth (`kBufferTypeLinearDepth` as it is);
   - the motion: ours is current minus previous, DLSS wants current → previous normalized, so `mvecScale = { -1/width, -1/height }`.

   **The open question is the motion's format:** the guide asks for RG16F or RG32F, ours is RGBA32F. Tried first as it is. If `sl.log` refuses it, `Rg32f` is added to `PassFormat` and the generator (plumbing, Claude).
6. **The check before step 3:** a temporary checkbox setting `guides = 1`, the outputs looked at in the Viewport:
   - the metal dragon black in the diffuse albedo, coloured in the specular one;
   - the Cornell walls coloured in the diffuse albedo, almost black in the specular one;
   - with `fixed_jitter`, the noisy image shaking sub-pixel from frame to frame, the same over the whole screen.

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

**Done 2026-12-10.** Split in four:
- **3a (user):** `Streamline::GetRenderExtent(mode, output)` through `slDLSSDGetOptimalSettings`. For 1920x1080: DLAA 1920x1080, Quality 1280x720, Balanced 1114x626, Performance 960x540, Ultra Performance 640x360.
- **3b (Claude):**
  - `VulkanPass::SetActive`: an inactive pass is neither recorded nor bypassed nor measured. `main.cpp` keeps two chains: OIDN's (Accumulate, both temporal passes, Denoise, DepthOfField, ToneMapping, Resample, Sharpen) and RR's (`DlssRR` + `ToneMappingRR`, a second ToneMapping, `PostProcessPass::SetName`). `UseDlss` activates one.
  - On RR's chain the scene gets `SetDlssGuides`, `SetFixedJitter` and `SetRenderExtent` (the ray tracer's resolution is RR's, the *Render scale* combo disabled). Accumulate's count stays 0, so the guides aren't averaged.
  - `Game/Runtime/src/DlssRRPass.*`: the output (`rgba16f`, the scene target's size), the six inputs to `eShaderReadOnlyOptimal` and the output to `eGeneral` before the evaluation, the `DlssFrame` (images with their layout, format and usage; jitter; `MotionScale = {-1/w, -1/h}`; the camera from the uniform; FOV `2 atan(TanHalfFovY)`, near 0.01, far 1000).
  - Reset on the first frame, on a new input or output image, on a mode change and on `Restart()` (a capture, a recording). Not on the scene's `HasChanged`, which is true at every frame anything moves.
  - The frame index grows every frame, evaluated or not: a failed frame's constants stay on its token (`eErrorDuplicatedConstants` on every frame after, the first try).
  - `FreeResources` only after the frame is submitted (`OnPresented`), and only once something was evaluated. Freed from the panel while the frame was being recorded, NGX destroyed images the command buffer still used: the buffer turned invalid and the submit asserted.
  - The *Debug/Denoiser* panel, `GRAM_DENOISER=oidn|dlss-rr`, `GRAM_DLSS_MODE=dlaa|quality|balanced|performance|ultra-performance`, `denoiser: dlss-rr <mode>` and `accumulation: none (…)` in the settings, and the history's length as the capture's sample count.
- **3c (user):** `Streamline::Evaluate`, as above. The matrices go from glm to Streamline by a plain copy: Streamline's are row vectors stored by rows, glm's column vectors stored by columns, so the same 64 bytes. One `ResourceTag` per image, each with its own `BufferType` (an ID, not a flag) and its own extent.
- **3d (user):** `DlssRRPass::FillMatrices`. The camera's basis (right, up, forward) is left-handed, as Streamline's view space is, so its columns with the position are the view-to-world matrix; the projection is `glm::perspectiveLH_ZO`, without the jitter. Last frame's from the uniform's `prev_*` vectors.

First look (`build/episode-5.5/captures/5.8-first-look/`, the dragon paused, 64 frames): RR's light and colours match the 4096-spp reference. It smooths the dragon's scales (a metal: its detail comes through the specular and normal guides), which OIDN keeps better. One frame: DLAA 18.7 ms, Quality 9.4, Performance 6.8; OIDN + Temporal 33.8.

**The crash on exit.** After an RR run, `slShutdown` returns `eErrorExceptionHandler`: an exception in `sl.common`'s shutdown, after `sl.dlss_d` shut down cleanly (Streamline writes a minidump in `C:\ProgramData\NVIDIA\Streamline\Game\`). Then the process segfaults. Every time in Quality, not always in DLAA and Performance; never on OIDN's chain. Not the cause: the passes destroyed (and RR's resources freed) before `slShutdown`, now done in `~VulkanRenderer`; the queue indices 0 instead of 1.

### 3e. The manual hooking's swapchain proxies

With `eUseManualHooking`, `ProgrammingGuideManualHooking.md` (sections 2.0 and 4.2) makes some Vulkan calls mandatory through Streamline's proxies: `vkCreateSwapchainKHR`, `vkDestroySwapchainKHR`, `vkGetSwapchainImagesKHR`, `vkAcquireNextImageKHR`, `vkQueuePresentKHR`, `vkDeviceWaitIdle` (and the surface's, `vkCreateWin32SurfaceKHR`/`vkDestroySurfaceKHR`, which GLFW makes here). The proxies come from the `vkGetDeviceProcAddr` that `sl.interposer.dll` exports; every other call stays Vulkan's own. Without the present, `sl.common`'s `presentCommon()` never runs: "incorrect behavior and memory growth", the likely cause of the exception at shutdown. The user's: `VulkanSwapchain` and `VulkanFrame` call the proxies when Streamline is ready.

Done 2026-12-10 (started by the user, finished by Claude):
- `Gram::SwapchainFunctions` (`Renderer/SwapchainFunctions.hpp`): the six `PFN_vk*`, `IsComplete`, `FirstMissing`. Plain Vulkan, so it compiles without DLSS (the Mac, mingw).
- `Streamline::SetDevice` fills it through the interposer's `vkGetDeviceProcAddr`; RR is supported only when all six are there. `GetSwapchainFunctions`.
- `VulkanRenderer::InitStreamline`, the swapchain's last constructor argument in the initializer list: `SetDevice` before the swapchain is made, then the functions, or `nullptr` (Vulkan's own) when DLSS isn't supported.
- `VulkanSwapchain` wraps each call (`CreateSwapchainKHR`, `DestroySwapchainKHR`, `GetSwapchainImagesKHR` private; `AcquireNextImage`, `Present`, `WaitIdle` public): the proxy when it has the functions, else Vulkan's own. `VulkanFrame::Begin` acquires through it, `VulkanDevice::Submit` presents through it, `Recreate` waits through it.
- `~VulkanRenderer`: after `slShutdown`, `ForgetFunctions`, so the swapchain's destructor (a member, run after the body) doesn't call a proxy Streamline no longer has.

Checked: `Shutdown Result::eOk` and exit 0 in DLAA, Quality (twice) and Performance, and on OIDN's chain (Release, the dragon, 8 frames). Debug's validation layers are silent. A window resize with RR on (`Recreate` through the proxies) is still to be tried by hand.

After 3e, from trying RR in the editor (2026-12-10):
- **The jitter.** A still image shook with *One jitter per frame* on, and stood still with it off. Two causes:
  - The guides and the motion came from `PrimaryHit`'s ray through the pixel's centre, while the colour was jittered. On a still camera the motion was `-jitter`, a new one every frame. The user's fix: `PrimaryHit` and `RayGen`'s motion start from `pixel + Jitter + 0.5`, as `CalculateRay` does.
  - What was left, on random-objects' and book's fine edges: the sign. DLSS wants our jitter negated on both axes (`DlssRRPass`: `frame.Jitter = -m_Scene.GetJitter()`), found by flipping each axis live.
- **The *Debug/Denoiser* panel** holds both chains: the radio buttons, then only the chosen one's collapsing header.
  - *OIDN + Temporal*: OIDN's settings (no panel of its own now) and the accumulation's (the old *Debug/Accumulation*).
  - *DLSS Ray Reconstruction*: the mode, each with its render resolution and `render -> output` next to it; the history; and RR's inputs (guides, jitter, *Show*), moved from the *Ray Tracer* panel.
  - No temporal pass on RR's chain: RR keeps its own history and wants the raw 1-spp frame.
- **The Profiler** lists the last frame's passes only, in their order: the inactive chain's passes leave it, and the GPU total no longer adds them. Their smoothed times are kept for when they run again.
- **First impressions, unmeasured:** 4K Quality ~30 FPS and Ultra Performance ~60 in motion; 1080p Quality ~80 and Ultra Performance ~145. The fastest modes trail in motion, the best ones far less. To look at in step 4: the Halton sequence has 32 phases, and DLSS asks for at least 8 × the scale squared (72 in Ultra Performance).

### 4. Measured

The same as Task 5.13 (`benchmarks/5.13-order/`):
- `cornell-box-dragon` on the orbit, 1080p output, 5–10 s recordings and their last frame;
- RR in Quality, Balanced and Performance;
- a 4096-spp reference capture for the still image.

Done when the blotches are gone in motion without trails (the Interlude's goal), with the frame time next to `Both`'s 32.7 ms.

**Measured 2026-12-10** (Release, RTX 5060 Ti at 175 Hz, the dragon's orbit, 1080p output, 1 spp, 10 s each, `GRAM_VSYNC=0`, the same build for both chains; `benchmarks/5.8-rr/`, copied with the last frames into `build/episode-5.5/captures/5.8-measured/`):

| Chain | Ray tracer | RayTracing ms | Denoiser ms | frame ms | FPS | slowest ms |
|---|---|---|---|---|---|---|
| OIDN + Temporal, `Both` (5.13's default) | 1920x1080 | 14.0 | 3.7 (`Denoise`) | 34.3 | 29.2 | 41.5 |
| RR DLAA | 1920x1080 | 9.0 | 6.4 (`DlssRR`) | 18.0 | 55.6 | 20.3 |
| RR Quality | 1280x720 | 4.4 | 4.0 | 11.2 | 89.6 | 19.2 |
| RR Balanced | 1114x626 | 3.2 | 2.9 | 8.8 | 114.1 | 10.5 |
| RR Performance | 960x540 | 2.6 | 2.6 | 7.8 | 127.6 | 9.6 |
| RR Ultra Performance | 640x360 | 1.3 | 1.6 | 5.7 | 176.2 | 13.9 |

- **Time.** RR's DLAA, at the same resolution as `Both`, is already 1.9× as fast: no OIDN round trip, no temporal passes, and its ray tracing 5 ms shorter (OIDN's asynchronous work no longer overlaps it). Quality is 3×, Ultra Performance 6×.
- `Both` measured 30.6 FPS on 2026-12-09 with V-Sync on; 29.2 here. The ray tracing is 3 ms slower in this run, and the cause isn't known.
- **The last frames.** `Both` trails along the box's outer edges: streaks past the right wall and a smear on the left one. RR has none, even in Ultra Performance from 640x360, and the dragon keeps more of its shape there than through OIDN.
- The frames aren't the same moment of the orbit. The time step is fixed per frame, so a faster chain gets further in 10 s. A frame-matched comparison would need a capture at a fixed frame count.
- **The Interlude's goal:** met. The user's live check, after the jitter fix: no trails in motion, in any mode.
- **What's left:** a haze on the front glass in motion, gone with the glass removed. The likely cause is the reflection's motion. The guides and the motion vectors describe the surface behind the pane (`TransparentGuides`, `PrimaryHit` through it), but what the pane reflects moves with the reflected object's depth, not the surface's. RR reprojects the reflection with the wrong motion and drops it over a few frames: the ghost games show in a puddle's reflection when the camera turns. RR's optional input `kBufferTypeSpecularHitDistance` (the distance to what the specular ray hit) lets it place reflections; an idea for later.
