# Wave 5 — Make it real time (plan, 2026-12-04)

Until now the ray tracer has worked by accumulation: a good image after hundreds of samples, not in one frame. Wave 5 makes it usable at every frame, with the camera and an object moving. Two tracks on one shared base:

- **Hardware ray tracing:** `RayQuery` on a device that supports it, the compute path kept and selectable.
- **A denoiser:** Intel Open Image Denoise (OIDN, Blender's), on the Mac first, then on Windows, with a temporal history in front of it.

Neither is enough alone: hardware ray tracing without a denoiser gives fast, noisy images; a denoiser without hardware ray tracing doesn't reach real time at Full HD. Proposed by Hermes (project-planning) on 2026-12-02, decided as Wave 5 the same day; rasterization moved to Wave 6. OIDN chosen by the user on 2026-12-04, over the SVGF-like filter Task 2.w had planned. Tasks 5.0–5.7 in the kanban; 5.3–5.6 were 3.x-b, 3.y, 2.z and 2.w.

## What's known

- **RTX 5060 Ti (Windows, driver 610.88): the entry gate is passed.** Checked 2026-12-02: `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, `VK_KHR_ray_tracing_pipeline` (+ `maintenance1`, `position_fetch`), `VK_EXT_ray_tracing_invocation_reorder`, and NVIDIA's own `VK_NV_*` extensions. Order of use: Task 5.5.
- **The compute baseline on the RTX exists:** `docs/wave-3-windows-rtx-benchmarks.md`. With the software BVH the RTX is 2.2× (`random-objects`) and 2.8× (`cornell-box`) the M4 Pro at 1920x1080, ~25 ms of ray tracing per frame at 1 sample (≈38 FPS with the UI), the lead shrinking at low resolutions. It also found rare NaN samples on NVIDIA only (black pixels, growing with the sample count): to fix before any comparison, and before the denoiser sees them.
- **M4 Pro:** neither MoltenVK nor KosmicKrisp exposes ray queries (checked 2026-11-10 and 2026-11-30). The Mac stays on compute and gets the denoiser.
- **Legion Go S:** `VK_KHR_ray_query` seen through RADV from the `gram` distrobox (listed twice: `VulkanDevice` must pick the device that has it); acceleration structures not checked yet. Optional, checked whenever convenient.
- **Geometry:** the triangle buffer holds 4096 triangles, the likely reason a Stanford dragon came out "dissolved".
- **The compute kernel:** `docs/wave-3-kernel-performance.md` (traversals duplicated by inlining, register pressure), which is why the comparison with `RayQuery` on the same GPU is worth making.

## OIDN, from its documentation (read 2026-12-04, v2.5.1)

Sources: [openimagedenoise.org/documentation.html](https://www.openimagedenoise.org/documentation.html), the [README](https://github.com/RenderKit/oidn) and [CHANGELOG](https://github.com/RenderKit/oidn/blob/master/CHANGELOG.md). Apache 2.0.

- **Devices:** CPU (x86-64 with SSE4.1, ARM64 including Apple silicon), SYCL (Intel GPUs), CUDA (NVIDIA, Turing to Blackwell), HIP (AMD, RDNA 2 to 4), Metal (Apple silicon, macOS Ventura+, since v2.2.0). **No Vulkan backend:** Vulkan only shares memory with it.
- **Sharing with Vulkan:** external memory imported with `oidnNewSharedBufferFromWin32Handle` (an NT handle, recommended on Windows) or `oidnNewSharedBufferFromFD` (opaque FD or dma-buf on Linux); support depends on the device and driver, queried through `externalMemoryTypes`, and the CPU device doesn't import at all (a host-copy fallback is expected). Metal buffers directly through `oidnNewSharedBufferFromMetal`. Semaphores shared since v2.5.0, only on CUDA (Windows, Linux) and HIP (Windows); otherwise `oidnSyncDevice`. **Textures can't be shared:** buffers, or linear-tiled images.
- **One frame at a time:** the `RT` filter "is *not* temporally stable". At 1 sample per pixel in motion it flickers unless it's fed a temporal history (Task 5.6).
- **Real time:** "depending on the hardware used, also for interactive or even real-time ray tracing"; `balanced` or `fast` quality for that (`fast`, v2.3.0, about 1.5–2× `balanced`; the default is `high`). Create the device and the filter once, not per frame; keep buffers on the device, use the async calls.
- **Guides:** `albedo` and `normal` images, optional; albedo helps most. With noise-free guides (first-hit values usually are), `cleanAux`; with noisy ones, prefilter them with their own `RT` filters.

**Open on the Mac:** getting the `MTLBuffer` behind a Vulkan buffer (MoltenVK's `VK_EXT_metal_objects`, unchecked here; KosmicKrisp unknown). Done instead (5.2a, 2026-12-04): the Metal device fed through host memory; it doubles the frame (57 → 118 ms at 1920x1080). What was built, how it works and the numbers: `docs/wave-5-denoiser.md`.

## Definition of done (proposed 2026-12-02, met 2026-12-08)

- **Main target:** a sustained 30 FPS, 1920x1080, 1 sample per pixel per frame, RTX 5060 Ti, Release, `RayQuery` plus the denoiser, over a deterministic sequence in which the Stanford bunny and the camera move around a static Stanford dragon. Measured with `gram benchmark`; captures show whether the denoiser keeps edges and leaves no trails behind.
- **The comparison:** on the same PC, compute and `RayQuery` with the same settings and the same `GRAM_CAPTURE` captures. Compute is the measured baseline, not assumed to reach 30 FPS.
- **Mac:** ~~compute plus the denoiser works with motion and is measured, with no threshold.~~ Dropped 2026-12-08 (the user): the Mac has neither ray queries nor a ray tracing pipeline, the compute kernel has been optimized as far as it goes (`docs/wave-3-kernel-performance.md`) and is off since Task 5.5 step 8, and it can't use the temporal pass (it writes no motion vectors). Real time on the Mac is rasterization's, in Wave 6, without a dive into Metal.
- **Legion Go S:** optional, only if it passes 5.1d.
- **Caveat:** `GRAM_CAPTURE` proves the paths agree on static images, not stability in motion. Ghosting and flicker need a benchmark with deterministic motion and recorded frames.

## Steps

1. **Capabilities and a measurement contract** (5.1a–d): the full extension list and the device with ray queries; the NVIDIA-only NaN samples; the path and the denoiser recorded in the benchmark's metadata, with fixed settings for paired captures; the Legion's acceleration structures, any time.
2. **OIDN** (5.2a on the Mac, 5.2b on Windows): albedo and normal written by the ray tracer, the `RT` filter on its output; on the Mac the CPU device first, then Metal if the buffer can be shared; on Windows CUDA with Vulkan memory imported. *Done when:* the static capture at 1 sample per pixel is clean without smoothed edges, and its cost is measured on both machines. It needs only today's scenes, so it can start before 5.3.
3. **The benchmark scene and its motion** (5.3): a lit room, a static Stanford dragon (reduced by the user), a Stanford bunny moving deterministically with the camera. Models from the Stanford 3D Scanning Repository (https://graphics.stanford.edu/data/3Dscanrep/, read 2026-12-04): credit the Stanford Computer Graphics Laboratory, no commercial use; the dragon and other culturally significant models are not to be animated, morphed or broken ("You can do anything you want to the Stanford bunny or the armadillo"). So the bunny moves and the dragon stays still; a note with the source and terms goes next to each model in the repo (the engine's MIT license doesn't cover them). Also a `Transform` and its previous value (from 3.z; the gizmos stay there). Done 2026-12-05 with Suzanne moving instead of the bunny (Blender's own model); the previous value moved to 5.6.
4. **A two-level BVH** (5.4): a tree per mesh, one over the instances, the 4096 limit solved on both paths, preferably by per-mesh allocation.
5. **`RayQuery` as a second, explicit path** (5.5): acceleration structures and ray queries first; `position_fetch` if cheap; a ray tracing pipeline (Shader Execution Reordering) later, if at all.
6. **Temporal accumulation and reprojection** (5.6): a history reprojected with the previous camera and object transform, rejected at disocclusions, fed to OIDN. Needs 5.3.
7. **Integration and the DoD** (5.7).

## Who writes what

By this repo's rule (Claude writes plumbing without learning value; new skills are the user's):

- **The user:** the test contract, transforms for the camera and objects, BLAS/TLAS and their updates, `RayQuery` in the shader, the temporal history and reprojection; OIDN's use (filter setup, guides, quality).
- **Claude:** Vulkan extensions and plumbing, buffers and scratch, external-memory and Metal sharing, integrating passes and guides, the Windows build and checks, the benchmark's metadata.

With OIDN the spatial filter is a library, not written here: the devlog says "integrated", not "wrote".

## Where real time goes after Wave 5 (2026-12-05)

The user's conclusion from the tests so far: on the Mac and the Legion Go S, real time means rasterization (Wave 6), not ray tracing. Neither has hardware ray tracing through Vulkan, and a Metal renderer only for it isn't worth writing. Wave 5's path, from the compute tracer to the denoiser and then `RayQuery`, is an exercise: to see from measurements why hardware ray tracing, learned denoisers and temporal reuse exist. A path tracer in compute shaders alone doesn't reach real time at Full HD, even on an RTX (25 ms at 1 sample per pixel before any denoising). Software ray tracing in real time exists (Lumen's software mode, voxel engines), but with simpler rays than a path tracer's. On the RTX: Ray Reconstruction and Super Resolution (Task 5.8) and many lights with ReSTIR (Task 5.10, then 5.11 in Interlude 5.5) are noted as ideas.

## Capabilities and the measurement contract (5.1a–c, 2026-12-05)

**Ray queries as a capability (5.1a).** `VulkanDevice::SupportsRayQuery` asks a physical device for `vkRayQueryExtensions` (`VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, and `VK_KHR_deferred_host_operations`, which the first one needs). Then it asks, through `getFeatures2`, for `accelerationStructure`, `rayQuery` and Vulkan 1.2's `bufferDeviceAddress`. A device with all of them gets +50000 in its score, enough to win within its tier but not to beat a better tier. The logical device enables them all, and `HasRayQuery()` reports it. The full extension list was already logged at trace level. The optional extensions that are offered but not enabled now show as `(optional)`. On the RTX machine the log shows the RTX 5060 Ti *supported* and the Intel UHD 770 *not supported* (listed twice by the loader), picks the RTX and enables them, with the validation layers quiet. The Mac is still to run: MoltenVK has neither extension, so it should report *not supported* and keep the compute path.

**The NVIDIA-only NaN samples (5.1b).** The cause is rough glass at the critical angle. `Scatter` decides between reflection and refraction about a GGX microfacet with `ri * sinTheta > 1`. Right at the limit, NVIDIA's `refract()` computes `k < 0` and returns (0, 0, 0) while that test said "refracts". The two are rounded differently by NVIDIA's compiler, and Apple's rounds them alike. A zero direction is on neither side, so the side test (`dot(direction, N) > 0`) let it through as a refraction. `normalize()` then made it NaN, and the running average kept the pixel black to the end. It happened at the cone's tip in `random-objects` and on the Cornell box's pane.

It was found with a temporary build that coloured each non-finite sample by where it first appeared: the sky, emission, the light sample, or `Scatter` per lobe, its attenuation or its direction. Every one of them, 94 and 15 pixels at 1024 samples, came from the transmission lobe's attenuation. The fix treats a degenerate direction like one on the wrong side: the smooth surface decides, and its own `refract` falls back to a reflection. With the fix, the same build found 0.

What stays:
- *Mark non-finite samples* in the Ray Tracer panel paints such a sample magenta until the accumulation restarts.
- Accumulate drops a non-finite sample (blend weight 0) instead of averaging it in.

At 4096 samples with Denoise off, `random-objects` and the Cornell box have 0 pure black pixels (64 and 54 before, `wave-3-windows-rtx-benchmarks.md`).

**The measurement contract (5.1c).** A recording and a capture now write the same settings. `VulkanRenderer::CollectBenchmarkSettings` gathers the note, the engine's settings and the game's. Besides the resolution, samples per frame, bounce limits, tone mapping, sky and BVH, they include:
- `ray_queries`;
- `scene`;
- `ray_tracing_path` (`compute` until 5.5 adds `RayQuery`);
- `denoiser` (which device, quality, shared or host memory);
- `disabled_passes`.

Every capture, from `GRAM_CAPTURE` or Take Picture, writes `<image>.json` beside it, adding `capture_samples`, `capture_frames`, `capture_seconds` and `capture_frame_ms`. `GRAM_DISABLE_PASSES="Denoise,ToneMapping"` does the Profiler panel's checkboxes without the editor, so a pair of captures can differ in one pass. Two compute baselines on the RTX (`random-objects`, 1920x1080, 256 samples, Denoise off) had the same settings and identical images, bit for bit; only the time differed, 61.7 and 61.3 ms a frame. With OIDN on (balanced, shared memory) the pair is identical too.

## Open

- The DoD's threshold (30 FPS at 1080p, 1 sample per pixel, on the RTX) is a proposal. OIDN's cost at 1920x1080 on the RTX is unknown until 5.2b measures it: with ~25 ms of compute ray tracing today, the 33 ms budget depends on `RayQuery` saving time.
- Its devlog: Episode 5.

## The DoD, measured (Task 5.7, 2026-12-08)

The configuration:
- the RTX 5060 Ti, Release, 1920x1080, 1 sample per pixel per frame;
- the ray tracing pipeline (`RayQuery`'s successor, Task 5.5), OIDN on CUDA (balanced, async, shared memory), then the temporal pass (Task 5.6) with a 15% clamp margin;
- `cornell-box-dragon`: the static Stanford dragon, Suzanne spinning in the bunny's place (5.3), the camera orbiting ±30° every 8 s;
- `GRAM_BENCHMARK` with its fixed 1/60 s step, two 20 s recordings in `benchmarks/5.7-final/dod/` next to the Release build.

| run | RayTracing | Denoise (copies) | Temporal | frame | FPS | slowest 1 s | slowest frame |
|---|---|---|---|---|---|---|---|
| 1 | 6.00 ms | 3.97 ms | 2.68 ms | 30.2 ms | 33.1 | 32.5 FPS | 33.6 ms |
| 2 | 5.72 ms | 3.88 ms | 2.68 ms | 28.9 ms | 34.6 | 33.9 FPS | 31.7 ms |

- **30 FPS sustained: met.** No 1-second interval falls under 32.5 FPS, and the slowest single frame is 33.6 ms.
- **Where the time goes.** The passes add up to ~16 ms of GPU time; the rest of the ~30 ms frame is the wait for OIDN on CUDA. The denoiser is the ceiling: OIDN's `Fast` quality, a smaller denoised image, or DLSS Ray Reconstruction (5.8) are where more frames would come from.
- **No trails: met, with the neighbourhood clamp.**
  - Without it, at the orbit's full speed, the temporal pass left horizontal trails beside the dragon and Suzanne, with the denoiser on or off. The edges' colours are blended (antialiasing, the lens), their depth is the wall's, so the depth test kept their history and the wall's motion dragged it.
  - Clamping the history to the 3x3 range of the denoised frame (TAA's clamp, the user's) cuts them. An exact min/max range let OIDN's frame-to-frame blotches back in on flat walls, where the range is nearly zero. Widened by 15% of the colour (`clamp_margin`, the *Debug/Accumulation* panel), the blotches settle and a dragged edge, far more than 15% off, still goes.
  - The clamp is off without a denoiser, where a frame's range is its noise.
  - Captures at the orbit's full speed: `benchmarks/5.7-final/speed/`.
- **The comparison on the same PC: met in Task 5.5 step 8.** Still, the pipeline at 5.13 ms against 68.5 for the compute kernel on the dragon, the same image (`docs/wave-5-hardware-ray-tracing.md`).
- **The Mac:** dropped (above). **The Legion Go S:** not run; it was optional.

A check of the denoiser's latency (the temporal pass's vectors delayed 0 to 3 frames) showed no difference beyond the orbit's run-to-run variation, so the computed 3 frames (async) stay.

## Closed (2026-12-08)

Wave 5 closes on that measurement. In motion the image has no trails, but it still has OIDN's blotches: a per-frame denoiser at 1 sample per pixel, with the temporal pass's clamp widened by 15% so it doesn't bring them back. Those blotches, many lights and a scene with a game's density move to Interlude 5.5 (*Realism*; tasks 5.5.0, 5.8, 5.11 and 5.12 in the kanban): DLSS Ray Reconstruction measured against OIDN + Temporal, ReSTIR DI, and Bistro or Sponza. Wave 6 stays the rasterizer.
