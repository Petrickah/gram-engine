# OIDN on the Mac — what was built and how it works (Task 5.2a, 2026-12-04)

A record and a reference for Episode 5: what the denoiser is, how a frame reaches it and comes back, what went wrong on the way, and the numbers. The plan it came from is `docs/wave-5-real-time.md` (with OIDN's documentation, read the same day); the kanban's *Done* entry for 5.2a is the short version.

Commits, in order: `af473f4` the dependency, `d6ba11b` the albedo and normal outputs, `3a95d0a` `DenoisePass` (async, on Metal), `764ef31` the book's scene out of `RayTracePass`, `84fae83` + `d3951a3` the Legion Go S, `ce6615d` the settings in benchmarks and Take Picture without Accumulate, `5a0b894` the guides on the color's own rays.

## What it is

Intel Open Image Denoise (OIDN 2.5.1, Apache 2.0) is the denoiser Blender's Cycles uses: a neural network that takes a noisy path-traced image and returns a clean one. Its `RT` filter takes three images:

| Image | What | In Gram |
|---|---|---|
| `color` | the noisy image, linear HDR (`hdr = true`) | Accumulate's output: one frame, or the average of many |
| `albedo` | the surface's own color, no light, in [0, 1] | the ray tracer's `albedo` output |
| `normal` | the surface's normal, in [-1, 1] | the ray tracer's `normal` output |

The two *guides* tell the network where an edge or a texture is real, so it doesn't blur it away as noise. Settings: `quality` (`fast`, `balanced`, `high`; `fast` and `balanced` are OIDN's advice for real time) and `cleanAux` (whether the guides are noise-free).

OIDN runs on its own devices: CPU, Metal (Apple silicon), CUDA, HIP, SYCL. It has no Vulkan backend; Vulkan can only share memory with it.

## Where it sits in the frame

```
RayTracer ──color──▶ Accumulate ──▶ Denoise ──▶ DepthOfField ──▶ ToneMapping ──▶ Resample ──▶ Sharpen
    │ albedo, normal ─────────────────▲
    └ depth ─────────────────────────────────────▲
```

After Accumulate, as Blender does it: samples are averaged first, the denoiser cleans what's left. With Accumulate disabled (the Profiler panel's checkbox) it denoises a single frame. Before DepthOfField, so the blur works on a clean image. The pass only exists where OIDN is linked (`GRAM_OIDN_ENABLED`: macOS, Linux x86-64, Windows with MSVC; not mingw); without it, DepthOfField takes Accumulate's output directly.

## The dependency (Claude, `af473f4`)

OIDN's prebuilt release packages, not vcpkg (its port builds from source, with ISPC and TBB). `GramEngine/CMakeLists.txt` picks the archive for the platform (arm64 and x86-64 macOS, x86-64 Linux, Windows with MSVC), downloads it with `FetchContent` (URL and SHA-256), and finds it with `find_package(OpenImageDenoise 2.5.1 EXACT CONFIG)` inside that folder only. Linked `PUBLIC` to `GramRenderer`, with `GRAM_OIDN_ENABLED`.

OIDN is a set of shared libraries loaded at run time: the core, one per device (`device_cpu`, `device_metal`, `device_cuda`, `device_hip`) and TBB. They're copied at configure time into `<build dir>/libraries/`. `gram build` copies that folder's files next to the executable, and `gram_add_runtime_libraries(Runtime)` gives the game an rpath to its own folder (`@executable_path`, `$ORIGIN`) and copies them for an IDE project.

**The Legion's crash** (`84fae83`): on Linux the game started and died silently. CMake writes a `RUNPATH`, which only applies to the executable's own dependencies, not to theirs: the game found `libOpenImageDenoise.so.2`, which then couldn't find `libOpenImageDenoise_core`. `--disable-new-dtags` makes it an old-style `RPATH`, which does apply to them. Found with `readelf -d` and `ldd` on the device's build.

## The guides from the ray tracer (user, `d6ba11b`, `5a0b894`)

Two new `Rgba32f` storage outputs in `RayTracer.pass.ron`. The first version took them from the camera's ray through the pixel's centre (`PrimaryHit`, already there for the depth output): noise-free, hence `cleanAux`. Glass had albedo 1 (OIDN's advice: white for a surface whose look is what's behind it).

That gave stair-stepped edges (see *The edges*). The version that stayed (`5a0b894`):

- **`RayColor` returns its first hit's albedo and normal** (`out float3 firstAlbedo, firstNormal`), so the guides come from the same jittered rays as the color and are averaged over the samples the same way. A ray that reaches the sky leaves them at 0.
- **Through smooth glass, the surface behind it.** OIDN's advice for specular surfaces: the guides of the first surface that isn't a perfect mirror or clear glass, its albedo tinted by what the ray went through (`attenuation`). "Smooth" is `roughness < 0.1`; rough glass blurs what's behind it, so it's its own surface, white. Glass seen against the sky keeps bounce 0's values (white, its own normal).
- **Averaged over the accumulation's frames**, like the color: a new uniform field `accumulated_frames`, and the shader blends `lerp(old, new, 1 / (n + 1))`, as Accumulate's blending does for the color (`if`, not `?:`: HLSL 2018 evaluates both sides, and the first frame must not read the image).

**The frame count problem** (Claude): Accumulate decided when to restart (the scene changed, its output was recreated, Take Picture) in its own uniform callback, but the ray tracer records before it and needs the same number. The decision moved forward: `RayTracePass::Fill` knows whether it restarts the accumulation itself (the scene changed; its outputs were recreated, seen through the image's generation), asks `main.cpp`'s callback for the frame's place (`SetAccumulation`), and Accumulate uses the number already decided. Accumulate disabled: 0 every frame.

**An HLSL detail found in review**: an `out` parameter never receives the caller's value. Initializing `firstAlbedo = 0` at the call site and leaving it unwritten in `RayColor` (a ray that misses at bounce 0) returned garbage; it's initialized inside the function now.

## `DenoisePass` (user's first version, rewritten with Claude, `3a95d0a`)

`Game/Runtime/src/DenoisePass.{hpp,cpp}`, a `VulkanPass` (not a `VulkanShaderPass`: no shader, only copies). OIDN can't read a Vulkan image, so every frame goes through host memory:

1. **GPU → host**: `copyImageToBuffer` of color, albedo and normal into host-visible buffers (cached, for reading), then a barrier to the host.
2. **Host → OIDN**: those bytes written into OIDN's own buffers (`oidn::BufferRef`, on the Metal device: OIDN copies them to the GPU).
3. **The filter**: `executeAsync()`, so the CPU doesn't wait for it.
4. **OIDN → host → GPU**: next frame, `sync()`, the output read into a host-visible upload buffer, `copyBufferToImage` into the pass's output.

Why it's shaped like that:

- **One set of buffers per frame in flight** (two). A frame's copies are done once `VulkanFrame::Begin` waited on that frame's fence, which is the next time the same slot comes round. So the image denoised is two to three frames old. Before the first result, the input is copied through as it is.
- **Images as RGBA floats, read as `Float3`** with a 16-byte pixel stride: OIDN ignores the alpha, no conversion pass.
- **One OIDN job at a time**: started in one frame, waited for in the next. The filter and its buffers are made once, remade only when the size or the settings change (OIDN's advice: never per frame). The destructor waits for the job (`sync`): closing the window while a job ran hung the process.
- **Slots in `std::optional`**: a slot holds buffers and their mappings. The implicit move assignment replaced the buffers first (freeing their memory) and unmapped after, on freed memory: Vulkan's validation errors, then a crash. `reset()` then `emplace()` destroys in reverse order of declaration, mappings first.

The **Debug/Denoiser** panel: the device (OIDN's choice, or any physical device it found), the quality, *Async* (off: the frame waits for the filter), *Clean aux*, and the CPU time the pass spends. Every setting is in a benchmark recording's `.json` (`"denoiser": "OIDN on Metal, fast, async, noisy aux"`, or `"off"`).

### The devices

- **M4 Pro**: Metal, by default. CPU on the same Mac: ~115 ms of CPU per frame with `high`, about half with `balanced` and async.
- **Legion Go S** (SteamOS, RDNA 2): OIDN found no GPU device there (its HIP device, for AMD, didn't come up; why wasn't investigated), so it picked the CPU: 1.2 s per frame, the console froze for good. `d3951a3`: where OIDN only finds the CPU, the pass starts disabled, with a warning (it can still be enabled from the Profiler panel). The Legion is set aside for the denoiser.
- **RTX 5060 Ti**: CUDA, Task 5.2b.

## The edges: guides on the color's rays

| Capture | Guides | Look |
|---|---|---|
| 1 spp, pixel centre | `PrimaryHit`, `cleanAux` | clean surfaces, **stair-stepped edges** on the torus and the monkey |
| 1 spp, color's rays | `RayColor`, `cleanAux` on | edges in place, but **dotted outlines**: noisy guides taken as clean |
| 1 spp, color's rays | `RayColor`, `cleanAux` off | **smooth edges**, no dots; slightly larger blotches on the cube's faces and the glass |
| 32 spp, color's rays | either | clean, smooth edges; only the cone stays blotchy |

Why the first one steps: the color comes from a ray jittered inside the pixel, so along an edge some pixels show the object and some the background, scattered. The guides came from the pixel's centre, so they draw a hard staircase. The network trusts the guides for where edges are, and the staircase wins.

With the guides on the same rays they agree with the color pixel for pixel, but at one sample they're as noisy as it is along every edge. Told they're clean (`cleanAux`), OIDN keeps their noise: the dots. Told they're noisy, it cleans them too and follows them: the edges come out smooth. *Clean aux* is off by default; at 32 samples both look the same.

At 1 sample an edge pixel is either object or background, never a mix: the denoiser removes noise, it doesn't antialias. The rest comes from the temporal history (5.6), which accumulates across frames even while things move.

The cone (`Red`, `Pr 0.2`) is rough glass by the 0.1 threshold, so its guide is plain white and its inside stays blotchy, even at 32 samples. Rough glass with 12 transmission bounces is very noisy at low sample counts; Blender's OIDN shows the same at 32.

Captures (git-ignored, on the Mac): `build/gram-engine/macos/release/benchmarks/5.2a-denoiser/2026-12-04_17-04-30_capture.png` (32 spp) and `2026-12-04_17-06-27_capture.png` (1 spp), pixel-centre guides; `screenshots/2026-12-04_15-36-36.png` / `15-36-49.png` (1 / 32 spp, color's rays, `cleanAux` on) and `15-41-36.png` / `15-41-46.png` (the same with it off). The screenshots' names are in UTC (17:36 local).

## The cost

M4 Pro, MoltenVK, Release, `random-objects`, 1920x1080 pinned, 100% render scale, 1 sample per frame, V-Sync off, OIDN on Metal, `fast`, async. Pixel-centre guides (the cost doesn't depend on that).

| Recording | Passes in the profiler (sum) | RayTracer | Frame | FPS |
|---|---|---|---|---|
| no Accumulate, no Denoise, 3 s (`17-12-53`) | 55.9 ms | 53.8 ms | **57.1 ms** | 17.5 |
| Denoise, no Accumulate, 3 s (`17-06-27`) | 65.2 ms | 60.2 ms | **118.6 ms** | 8.4 |
| Denoise and Accumulate, 32 samples (`17-04-30`) | 71.3 ms | 59.9 ms | **118.0 ms** | 8.5 |

**The denoiser costs ~61 ms a frame on the Mac, doubling it.** The profiler doesn't show it: it times Vulkan's command buffers, and OIDN's Metal work runs outside them, on the same GPU. Its *Denoise* column (~1 ms) is only the copies. The ray tracer itself gets ~6 ms slower with OIDN running, the two sharing the GPU. How the 61 ms split between OIDN's network and the copies through host memory (33 MB per image at 1920x1080 in RGBA floats: three out and one back every frame, plus OIDN's own uploads to the GPU) isn't measured.

So on the Mac the denoiser works, and the image is what the DoD asked for, but the Mac won't run in real time with it. The 33 ms budget is for the RTX (5.2b, CUDA with Vulkan memory imported, no host copies) with `RayQuery` (5.5).

## On Windows, as it is (Task 5.2b, first step, 2026-12-04)

`DenoisePass` unchanged, MSVC Release build: OIDN picked its CUDA device on the RTX 5060 Ti (driver 610.88) by itself. Four recordings and two Take Picture screenshots, compared with the recordings of 2026-12-02 (`docs/wave-3-windows-rtx-benchmarks.md`, before the denoiser and before the guide outputs).

### The cost

1920x1080, 100% render scale, 1 sample per frame, V-Sync off, SAH BVH. Means over every 0.5 s interval but the first. Files: `build/gram-engine/windows/release/benchmarks/2026-12-04_18-4*` and `wave_3_benchmarks_initial/2026-12-02_*`, not in git.

| Recording | Scene | Accumulate | Denoiser | RayTracer ms | Denoise ms | DoF ms | Frame ms | FPS |
|---|---|---|---|---|---|---|---|---|
| `12-02_17-56-36` | random-objects | 4096 samples | none | 24.9 | — | 0.25 (lens) | **26.2** | 38.3 |
| `18-42-49` | random-objects | off, 3 s | fast, clean aux | 53.4 (44.4–59.6) | 5.0 | 1.06 | **60.6** | 16.6 |
| `18-43-14` | random-objects | 32 samples | fast, clean aux | 42.8 | 5.0 | 1.06 | **49.8** | 20.1 |
| `12-02_18-01-46` | cornell-box | 4096, caustics | none | 25.1 | — | 0.25 (lens) | **26.5** | 38.0 |
| `18-45-42` | cornell-box | off, 3 s | fast, clean aux | 40.7 | 5.8 | 0.31 | **48.0** | 20.9 |
| `18-46-11` | cornell-box | 32 samples | fast, clean aux | 41.1 | 5.9 | 0.37 | **48.5** | 20.6 |

- **The denoiser adds 22–34 ms a frame: 26 → 48–61 ms, 38 → 17–21 FPS.** On the Mac it added ~61 ms (57 → 118), so the RTX pays about half, but it's still over the 33 ms budget by 15–28 ms.
- **The *Denoise* column is the copies, and it's 5–6 ms here, not ~1 ms as on the Mac.** Three `copyImageToBuffer` into host memory and one `copyBufferToImage` back: 4 × 33 MB = 133 MB a frame across PCIe, ≈ 25 GB/s. The Mac's memory is unified, so its copies never leave the RAM.
- **OIDN's own work shows up in the RayTracer column** (+16–28 ms against 24.9). The profiler times Vulkan's command buffers; the filter runs on the same GPU in a CUDA context, and NVIDIA time-slices between the two, so the ray tracer's timestamps cover the moments the GPU spent on CUDA. Only part of that is the network: OIDN's own uploads and readbacks (`write`/`read` of the same 133 MB, from Vulkan's mapped memory, which CUDA hasn't pinned) are in there too. Without accumulation the RayTracer column swings between 44 and 60 ms from one interval to the next; with it, it's steady around 42. Not explained.
- **Not all of it is OIDN**: the ray tracer now writes two more `Rgba32f` images (the guides, `d6ba11b`/`5a0b894`) and `RayColor` carries two more `out` values (registers: `docs/wave-3-kernel-performance.md`), and depth of field moved from the lens to the post-process (`DoF` 0.25 → 1.06 ms on random-objects). **Missing to split it**: one recording with *Denoise* unchecked in the Profiler panel, same settings, which gives the ray tracer with its guides but without OIDN beside it.
- The CPU doesn't limit the frame (frame ≈ the sum of the GPU passes), but the pass's CPU time (*CPU ms* in the panel: `sync`, three `write`s and a `read`) isn't in the recordings.

### The images

1 sample without Accumulate: `screenshots/2026-12-04_16-41-46.png` (random-objects) and `16-44-43.png` (cornell-box), 18:41 and 18:44 local; probably the same settings as the recordings (fast, *Clean aux* on: the defaults are balanced and off). Against the 4096-sample captures of 2026-12-02 and the 32-sample denoised ones of today:

- **random-objects, 1 sample**: from a frame that's all noise to a readable image: the shadow's soft edge, the cube's and the icosphere's faces, the gold's highlights are in place. But the outlines are **dotted and ragged** (the torus, the cylinder's rim, the cube's edges): the Mac's *Clean aux* on at 1 sample, noisy guides taken as clean. The glass (the cone, the red sphere) comes out **blotchy, like watercolour**, and the monkey's darker creases keep specks.
- **random-objects, 32 samples, denoised**: close to the 4096 reference. The cone's inside and the red sphere's reflections are still blotchier than the reference's; the sparkles at the cone's base in the reference (rough glass, 12 transmission bounces) are gone.
- **cornell-box, 1 sample**: the walls turn into **low-frequency blotches**, the monkey's face (eyes, brow) is smeared away, and the box's seams and outer edges are dotted. Suzanne is a metal at roughness 0.5 (`Pm 1`, `Pr 0.5`): what shows on it is the room's reflection, which the guides know nothing about (a flat cyan albedo, faceted normals), so at 1 sample the network has only noise to go on.
- **cornell-box, 32 samples, denoised**: clean walls and a clean contact shadow, but the monkey is **softer than the reference**: the eyes and the facets around them are flattened. OIDN's advice for glossy surfaces is the albedo and normal of what they reflect, as the guides already do through smooth glass; rough metal is the case left.
- **The black dots** (the rare NaN samples on NVIDIA, Task 5.5) are in both 4096 references, on the floor and the walls, and in none of today's images. That isn't a fix: 32 samples give a NaN far fewer chances to land than 4096, and an accumulated NaN stays.

To do before the next comparison: the 1-sample captures again with *Clean aux* off (on the Mac that removed the dots on the edges), and *balanced* beside *fast*.

### The second round: what is OIDN, what isn't

random-objects only, the same settings (1920x1080 pinned, 1 sample, Accumulate off, 3 s, noisy aux from here on). `cornell-box` wasn't repeated: on the RTX both scenes cost the same within 2% (2026-12-02), and so they did with the denoiser in the first round (48 vs 50–60 ms); OIDN's cost depends on the pixel count, not on what's in them.

| Recording | Denoise | RayTracer ms | Denoise ms | Frame ms | FPS |
|---|---|---|---|---|---|
| `12-02_17-56-36` (before the guides) | — | 24.9 | — | 26.2 | 38.3 |
| `19-01-23` | **off** (bypassed: a blit) | 31.2 (28.3–33.3) | 0.21 | **33.6** | 29.8 |
| `19-03-04` | fast, sync | 49.1 | 7.2 | **58.8** | 17.0 |
| `19-01-43` | balanced, sync | 51.0 | 8.7 | **62.1** | 16.1 |
| `18-42-49` (first round) | fast, async, clean aux | 53.4 | 5.0 | 60.6 | 16.6 |
| `12-02_17-58-55` (50% + FSR, before the guides) | — | 8.6 | — | 9.5 | 106.6 |
| `19-04-25`, **50% + FSR** (OIDN on 960x540) | fast, async | 19.6 | 1.8 | **22.5** | 44.8 |

What it says:

- **The guides cost 6.3 ms by themselves** (RayTracer 24.9 → 31.2, +25%), with OIDN switched off: the frame is already at the budget (33.6 ms) before any denoising. Writing two more `Rgba32f` images is ~66 MB a frame, a fraction of a millisecond at 448 GB/s, so the likely cause is the kernel's registers: `RayColor` carries `firstAlbedo`/`firstNormal` (and the tint through glass) along the whole path (`docs/wave-3-kernel-performance.md`). The first version, guides from `PrimaryHit`, cost almost nothing (the ray was already traced for the depth). A lead, not measured.
- **OIDN adds 25 ms with *fast*, 28.5 with *balanced*** (33.6 → 58.8 / 62.1). Of that, 7–8.5 ms is the copies (the *Denoise* column, against 0.2 for the bypass), and 18–20 ms shows up in the ray tracer's time: the network and OIDN's own transfers, sharing the GPU.
- **Async doesn't help** (fast: 58.8 ms sync, 60.6 async). The GPU is the limit either way. For the same reason sync mode doesn't isolate the network: with two frames in flight, the filter still runs beside the previous frame's ray tracer.
- **At 50% render scale with FSR it's already under budget: 22.5 ms, 45 FPS**, with ~10 ms to spare. OIDN gets a quarter of the pixels and the copies drop to 1.8 ms. Against the 9.5 ms of the same setting before the guides and the denoiser, it adds ~13 ms.
- **Removing the copies** is worth ~7–8.5 ms at Full HD plus part of the 18–20 (OIDN's own uploads and readbacks), so Full HD would land somewhere around 40–50 ms: still over 33. At 50% + FSR it would go from ~22.5 to under 20.

The images, 1 sample, *Clean aux* off, 100% without FSR, fast and balanced: `screenshots/2026-12-04_17-07-07.png` and `17-07-15.png` (19:07 local; `17-04-53`/`17-04-59` before them were taken with settings not noted, and are left out). **The dotted outlines are gone**, as on the Mac: the torus, the cylinder's rim and the cube's edges are smooth, at the price of a slightly softer image. The two qualities differ little at a glance. The glass is the weak spot in both: the cone and the red sphere still come out as soft blotches, since the rough glass's guide is plain white and at 1 sample the network has nothing else to follow.

### Removing the copies through host memory

**Worth doing, but it won't reach 33 ms by itself.** What it removes: the 5–6 ms of *Denoise*, OIDN's own 133 MB of uploads and readbacks, and the CPU's `write`/`read`. What it keeps: the network's time on the GPU, which is likely the larger share of the 16–28 ms. With the software BVH the budget left beside the ray tracer is ~7 ms (33 − 26). To know how much the copies are worth before writing them: the *Denoise*-off recording (done: *The second round* above). Sync mode doesn't isolate the network, as it turned out: two frames in flight keep the GPU busy beside it. The pass already runs at the ray tracer's resolution, before Resample: at 50% render scale with FSR, OIDN gets 960x540, a quarter of the pixels.

What OIDN 2.5.1 offers (`oidn.h` and the README in the package):

1. **Memory.** `oidnNewSharedBufferFromWin32Handle(device, OPAQUE_WIN32 | DEDICATED, handle, nullptr, size)`, OPAQUE_WIN32 being the one the README recommends on Windows; first check the device's `externalMemoryTypes`. On Vulkan's side: `VK_KHR_external_memory_win32`, four device-local buffers allocated with `VkExportMemoryAllocateInfo` (`eOpaqueWin32`) and `VkMemoryDedicatedAllocateInfo`, the handle from `vkGetMemoryWin32HandleKHR` (OIDN doesn't take ownership: closed with `CloseHandle` after the import). OIDN must run on the same physical GPU: `oidnNewDeviceByUUID` with Vulkan's `VkPhysicalDeviceIDProperties::deviceUUID`, not OIDN's own choice. The image ↔ buffer copies stay (OIDN doesn't share textures), but inside the VRAM: 133 MB read and written at the card's ~448 GB/s is well under a millisecond. Later, if it matters, the ray tracer could write those buffers directly (or linear-tiled images, which the README suggests).
2. **Synchronization.** OIDN 2.5 imports semaphores itself, so no CUDA Toolkit is needed in the game: a Vulkan timeline semaphore exported through `VK_KHR_external_semaphore_win32` as an NT handle, imported with `oidnNewSharedSemaphoreFromWin32Handle(device, TIMELINE_SEMAPHORE_WIN32, …)` (check `externalSemaphoreTypes`), then `oidnWaitSemaphoresAsync` (the copies done) → `executeAsync` → `oidnSignalSemaphoresAsync` (the output written), and the submit that copies the output into the image waits on that value. The README asks for a host-synchronized fallback anyway: devices and drivers may not support it. So, in order: shared memory with the host sync of today (`sync()`, the two slots) first; the semaphores second.
3. **What it changes in the engine.** With the semaphores the frame could denoise its own image instead of one two to three frames old, but then the frame is two submits (up to the copies into the shared buffers, then the rest after OIDN's signal), where `VulkanFrame` makes one today. With the two slots kept, the filter reads a different set of buffers each frame: one filter per slot (OIDN's scratch memory twice) or `setImage` + `commit` every frame, whose cost isn't known.

### Shared memory, step 1: written (Claude, 2026-12-04)

The images now stay on the GPU on Windows; the host path stays for the Mac, the Legion, and any device or driver that can't share.

- **The engine.** `VulkanRendererSpecification::m_OptionalDeviceExtensions` (`VK_KHR_external_memory_win32` on Windows): enabled when the chosen device offers them, never a reason to reject one (`VulkanDevice::IsExtensionEnabled`). `VulkanDevice::GetDeviceUUID()` (`VkPhysicalDeviceIDProperties`). `VulkanBuffer::CreateExported(device, size, usage)`: device-local, a dedicated allocation, created and allocated for an opaque NT handle; `ExportWin32Handle()` returns a new handle in a `std::shared_ptr<void>` that closes it (`vkGetMemoryWin32HandleKHR`, looked up with `vkGetDeviceProcAddr`: the loader doesn't export extension functions; `<windows.h>` and `vulkan_win32.h` in `VulkanBuffer.cpp` only). `GRAM_PLATFORM_WINDOWS` in `Common.hpp`.
- **The device.** *Automatic* now means the GPU Vulkan runs on: the OIDN physical device whose UUID matches Vulkan's, else OIDN's own choice. Shared memory is used when that match holds, the extension is enabled, and the OIDN device lists `OpaqueWin32` in `externalMemoryTypes`; the log says which, or why not. The panel's device list marks *Vulkan's GPU*.
- **Three sets, rotated by the pass's frame count.** Each set holds three input buffers and one output buffer, exported by Vulkan and imported by OIDN (`OpaqueWin32 | Dedicated`, the whole allocation). Each set also has its own filter: OIDN's filters on one device share their scratch memory, so three cost little, and switching the images of one filter every frame would need a `commit` per frame, which OIDN advises against. Frame N copies its images into set N % 3, starts a job on set (N + 1) % 3 (frame N − 2's images: `Begin` waited for that frame) writing set N % 3's output, and frame N + 1 copies that output into the image. Two sets weren't enough: OIDN would write an output the previous frame's commands may still be reading. With three, neither side touches what the other might be using, and the host sync of today is enough (no semaphore). The image is two frames behind, one less than through host memory.
- **Ownership.** The inputs are released to `VK_QUEUE_FAMILY_EXTERNAL` after the copies into them, and the output is acquired from it before the copy out. The Debug build's validation layers report nothing.
- **Fallbacks.** If an export or an import fails, the warning says so and the pass goes back to host memory until the device changes. The panel's *Shared memory* checkbox forces the host path, for an A/B comparison in the same session. The benchmarks' `denoiser` setting ends in `shared memory` or `host memory`.
- **Checked here**: the Release and Debug builds, a `GRAM_CAPTURE` of 16 samples, denoised. Not measured yet.
- **The first bug: CUDA won't import the same memory twice.** The first test in the editor fell back to host memory with `importing Vulkan's memory: OS call failed or operation not supported on this OS`, then `creating the filter: out of memory`. Changing the quality (balanced → fast) had dropped the imports with the filters and imported the same Vulkan buffers again, which CUDA refuses. The capture test never changed a setting, so it missed this. Both recordings of that session (`19-19-31`, `19-20-21`) ran through host memory (their `denoiser` says so), and the checkbox, greyed after the fallback, couldn't be unticked. Now the imports live as long as the Vulkan buffers. A settings change remakes the filters only. A device change remakes the buffers too (after a `waitIdle`), so the new device imports new memory. Reproduced and checked with a temporary test that changed the settings, then the device, every 60 frames: no warning after the fix. An unavailable *Shared memory* now shows unticked.

### Shared memory against host memory: measured

random-objects, 1920x1080 pinned, 1 sample, Accumulate off, async, noisy aux, 3 s, one session (after the fix). Each pair differs only in the *Shared memory* checkbox.

| Recording | Render scale | Quality | Images through | RayTracer ms | Denoise ms | Frame ms | FPS |
|---|---|---|---|---|---|---|---|
| `19-01-23` (Denoise off, earlier session) | 100% | — | — | 31.2 | 0.21 | 33.6 | 29.8 |
| `19-29-48` | 100% | balanced | host memory | 47.1 | 8.33 | **58.0** | 17.2 |
| `19-29-30` | 100% | balanced | **shared memory** | 44.9 | 2.24 | **49.6** | 20.2 |
| `19-30-52` | 50% + FSR | fast | host memory | 12.8 | 1.47 | **15.4** | 65.2 |
| `19-30-42` | 50% + FSR | fast | **shared memory** | 12.5 | 0.56 | **14.2** | 70.6 |
| `19-30-23` | 50% + FSR | balanced | **shared memory** | 14.4 | 0.55 | **16.1** | 62.7 |

- **At Full HD, shared memory saves 8.4 ms a frame (58.0 → 49.6, −15%).** The *Denoise* column drops by 6.1 ms (8.33 → 2.24), and the ray tracer drops by 2.2 ms: OIDN's own uploads and readbacks, which no longer share the GPU with it. The 2.24 ms left is more than VRAM copies of 133 MB should take (~0.6 ms at 448 GB/s): the column is stretched by CUDA's work time-slicing with it, like the ray tracer's.
- **What OIDN still costs at Full HD is the network: ~16 ms** (49.6 against 33.6 with the pass off), against ~24 ms through host memory. **1920x1080 stays over the 33 ms budget** by ~17 ms with balanced. *Fast* wasn't recorded at 100% in this session; from the second round it's ~3.4 ms cheaper than balanced, so it should land around 46 ms, still over.
- **At 50% + FSR everything fits**: 14.2 ms with fast, 16.1 with balanced (62–70 FPS), half the budget. There the copies are a quarter of the size, so sharing saves only 1.2 ms.
- **Session to session**: the host path at 50% + FSR, fast, measured 22.5 ms in the second round (`19-04-25`, the build before shared memory) and 15.4 ms here. The code of that path didn't change; why the earlier session was slower isn't known. Comparisons in this section are within one session.

What it means for the rest of 5.2b:

- **Timeline semaphores (step 2) aren't worth it now.** They would remove the CPU's `sync()` and one frame of delay, but the frame is GPU-bound (frame ≈ the sum of the passes), so they wouldn't buy GPU time.
- The DoD ("runs on the RTX with no copy through host memory, and its cost at 1920x1080 measured against the 33 ms budget") is met: 49.6 ms with balanced, over the budget. 50% + FSR is under it with room to spare. The levers left for Full HD are outside the denoiser: the guides' 6.3 ms in the ray tracer, and `RayQuery` (5.5).

### And the Mac, with Metal (Task 5.2e, written 2026-12-04)

Planned through MoltenVK's `VK_EXT_metal_objects`, done instead with `VK_EXT_external_memory_metal`, which both Mac drivers offer (MoltenVK and KosmicKrisp, `vulkaninfo`) and which is the Windows path with another handle type: the same `VulkanBuffer::CreateExported` (dedicated, device-local) allocated for `VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLBUFFER_BIT_EXT`, then `ExportMetalBuffer()` (`vkGetMemoryMetalHandleEXT`: the `id<MTLBuffer>` behind the memory, not retained) imported with `oidnNewSharedBufferFromMetal` (the C function: the C++ overload takes `id<MTLBuffer>` and exists only in Objective-C). The three rotated sets, the host sync and the fallbacks of `RecordShared` are unchanged.

- **The engine.** `GRAM_VULKAN_EXTERNAL_MEMORY` (`Gram/Renderer/Common.hpp`, Windows and Apple) and `vkExternalMemoryExtension` (`VK_KHR_external_memory_win32` / `VK_EXT_external_memory_metal`), the optional extension; `vulkan.hpp` names the handle type only with `VK_USE_PLATFORM_METAL_EXT`, so the C value is cast.
- **The same GPU.** OIDN's Metal device has no UUID (and MoltenVK's and KosmicKrisp's differ), so `IsSameGpu` falls back to a Metal device with Vulkan's device name ("Apple M4 Pro"). The import needs OIDN on Metal; the CPU device falls back to host memory.
- **First run** (Debug, `GRAM_CAPTURE` at 16 samples): `the images stay on the GPU`, no OIDN or validation error, a clean denoised capture. OIDN accepted MoltenVK's buffers (its doc asks for shared or private storage with hazard tracking).

Measured (user, 2026-12-04, `build/gram-engine/macos/release/benchmarks/5.2e-shared-memory/`, its `comparison.png`; next to the folders `full-hd-denoiser.png` puts 5.2a's no-denoise and fast runs beside these, `fsr-50-denoiser.png` the 50% pair): M4 Pro, MoltenVK, Release, `random-objects`, 1920x1080 pinned, 1 sample, Accumulate off, OIDN on Metal, **balanced**, async, noisy aux, 3 s each, one session; each pair differs only in the *Shared memory* checkbox (the last recording's note says "no shared memory", copied from the one before; its `denoiser` setting says shared).

| Render scale | Host memory | Shared memory | Saved | Passes sum (shared) | Outside the profiler (shared) |
|---|---|---|---|---|---|
| 100%, no FSR | 158.8 ms (6.3 FPS) | 147.5 ms (6.8 FPS) | 11.3 ms (7%) | 70.2 ms | ~77 ms |
| 50% + FSR | 41.7 ms (24.0 FPS) | 38.7 ms (25.8 FPS) | 2.9 ms (7%) | ~23 ms | ~16 ms |

- **The copies were ~11 ms of the Mac's frame at Full HD**, ~3 ms at 50%: about a quarter, as the four times smaller images predict. What's left outside the profiler, ~77 ms at Full HD, is OIDN's network on the GPU, which no sharing removes.
- **Balanced, not fast**: 5.2a's 118 ms was with `fast`; these are with `balanced`, so they don't compare with it directly.
- **The image** is the same: the shared path's 1 sample capture is as clean as the host path's.
- Short recordings (5–6 rows at 7 FPS), but both pairs agree on the direction and the size.

So the Mac does what Windows does, at a smaller gain; the Mac's real cost is the network (~77 ms balanced at Full HD), and 50% + FSR (38.7 ms) is the only setting near the budget there. OIDN has no Metal semaphore to import; ordering on one queue (`oidnNewMetalDevice` with MoltenVK's `MTLCommandQueue`, `VK_EXT_metal_objects`) would replace the host sync, untried and, as on Windows, probably not worth it while the frame is GPU-bound.

## Left, and next

- **Copies on the Mac** (5.2e, done): Vulkan memory imported by OIDN's Metal device; 158.8 → 147.5 ms at Full HD, 41.7 → 38.7 ms at 50% + FSR, balanced (*And the Mac, with Metal* above).
- **Windows** (5.2b): measured as it is (above: 48–62 ms a frame at Full HD, 22.5 ms at 50% + FSR; the guides alone +6.3 ms); Vulkan memory exported as an NT handle and imported by OIDN, with the host sync, is written and measured (*Shared memory against host memory*: 58.0 → 49.6 ms at Full HD with balanced, 14.2 ms at 50% + FSR with fast); OIDN's timeline semaphores left out, the frame being GPU-bound.
- **Release notices**: OIDN and TBB (Apache 2.0) in `tools/release/make_release.py`'s `THIRD_PARTY_NOTICES.txt`.
- **Temporal stability** (5.6): OIDN's `RT` filter works one frame at a time and flickers in motion at 1 sample without a reprojected history.

## Who wrote what

- **The user**: the decision for OIDN (over a hand-written SVGF-like filter), the first `DenoisePass` (constructor, OIDN's device and filter, the buffers' shape), the guides in the shader (both versions, glass included), the tests, captures and benchmarks on the Mac and the Legion.
- **Claude**: the dependency (CMake, the libraries next to the executable, gram's copy, the Linux rpath), `DenoisePass`'s rewrite (slots, async with `BufferRef`, the panel, the settings in benchmarks, CPU-only off), `VulkanBuffer::Mapping`'s move assignment and `Data()`, the frame count passed to the ray tracer, Take Picture with Accumulate disabled, the shared memory (NT handles on Windows, `MTLBuffer`s on the Mac).

As the plan says: the spatial filter is a library, so the article says "integrated", not "wrote".
