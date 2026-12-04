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

## Definition of done (proposed, to confirm)

- **Main target:** a sustained 30 FPS, 1920x1080, 1 sample per pixel per frame, RTX 5060 Ti, Release, `RayQuery` plus the denoiser, over a deterministic sequence in which the Stanford bunny and the camera move around a static Stanford dragon. Measured with `gram benchmark`; captures show whether the denoiser keeps edges and leaves no trails behind.
- **The comparison:** on the same PC, compute and `RayQuery` with the same settings and the same `GRAM_CAPTURE` captures. Compute is the measured baseline, not assumed to reach 30 FPS.
- **Mac:** compute plus the denoiser works with motion and is measured, with no threshold.
- **Legion Go S:** optional, only if it passes 5.1d.
- **Caveat:** `GRAM_CAPTURE` proves the paths agree on static images, not stability in motion. Ghosting and flicker need a benchmark with deterministic motion and recorded frames.

## Steps

1. **Capabilities and a measurement contract** (5.1a–d): the full extension list and the device with ray queries; the NVIDIA-only NaN samples; the path and the denoiser recorded in the benchmark's metadata, with fixed settings for paired captures; the Legion's acceleration structures, any time.
2. **OIDN** (5.2a on the Mac, 5.2b on Windows): albedo and normal written by the ray tracer, the `RT` filter on its output; on the Mac the CPU device first, then Metal if the buffer can be shared; on Windows CUDA with Vulkan memory imported. *Done when:* the static capture at 1 sample per pixel is clean without smoothed edges, and its cost is measured on both machines. It needs only today's scenes, so it can start before 5.3.
3. **The benchmark scene and its motion** (5.3): a lit room, a static Stanford dragon (reduced by the user), a Stanford bunny moving deterministically with the camera. Models from the Stanford 3D Scanning Repository (https://graphics.stanford.edu/data/3Dscanrep/, read 2026-12-04): credit the Stanford Computer Graphics Laboratory, no commercial use; the dragon and other culturally significant models are not to be animated, morphed or broken ("You can do anything you want to the Stanford bunny or the armadillo"). So the bunny moves and the dragon stays still; a note with the source and terms goes next to each model in the repo (the engine's MIT license doesn't cover them). Also a `Transform` and its previous value (from 3.z; the gizmos stay there).
4. **A two-level BVH** (5.4): a tree per mesh, one over the instances, the 4096 limit solved on both paths, preferably by per-mesh allocation.
5. **`RayQuery` as a second, explicit path** (5.5): acceleration structures and ray queries first; `position_fetch` if cheap; a ray tracing pipeline (Shader Execution Reordering) later, if at all.
6. **Temporal accumulation and reprojection** (5.6): a history reprojected with the previous camera and object transform, rejected at disocclusions, fed to OIDN. Needs 5.3.
7. **Integration and the DoD** (5.7).

## Who writes what

By this repo's rule (Claude writes plumbing without learning value; new skills are the user's):

- **The user:** the test contract, transforms for the camera and objects, BLAS/TLAS and their updates, `RayQuery` in the shader, the temporal history and reprojection; OIDN's use (filter setup, guides, quality).
- **Claude:** Vulkan extensions and plumbing, buffers and scratch, external-memory and Metal sharing, integrating passes and guides, the Windows build and checks, the benchmark's metadata.

With OIDN the spatial filter is a library, not written here: the devlog says "integrated", not "wrote".

## Open

- The DoD's threshold (30 FPS at 1080p, 1 sample per pixel, on the RTX) is a proposal. OIDN's cost at 1920x1080 on the RTX is unknown until 5.2b measures it: with ~25 ms of compute ray tracing today, the 33 ms budget depends on `RayQuery` saving time.
- Its devlog: Episode 5.
