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

Captures (git-ignored, on the Mac): `build/gram-engine/macos/release/benchmarks/2026-12-04_17-04-30_capture.png` (32 spp) and `2026-12-04_17-06-27_capture.png` (1 spp), pixel-centre guides; `screenshots/2026-12-04_15-36-36.png` / `15-36-49.png` (1 / 32 spp, color's rays, `cleanAux` on) and `15-41-36.png` / `15-41-46.png` (the same with it off). The screenshots' names are in UTC (17:36 local).

## The cost

M4 Pro, MoltenVK, Release, `random-objects`, 1920x1080 pinned, 100% render scale, 1 sample per frame, V-Sync off, OIDN on Metal, `fast`, async. Pixel-centre guides (the cost doesn't depend on that).

| Recording | Passes in the profiler (sum) | RayTracer | Frame | FPS |
|---|---|---|---|---|
| no Accumulate, no Denoise, 3 s (`17-12-53`) | 55.9 ms | 53.8 ms | **57.1 ms** | 17.5 |
| Denoise, no Accumulate, 3 s (`17-06-27`) | 65.2 ms | 60.2 ms | **118.6 ms** | 8.4 |
| Denoise and Accumulate, 32 samples (`17-04-30`) | 71.3 ms | 59.9 ms | **118.0 ms** | 8.5 |

**The denoiser costs ~61 ms a frame on the Mac, doubling it.** The profiler doesn't show it: it times Vulkan's command buffers, and OIDN's Metal work runs outside them, on the same GPU. Its *Denoise* column (~1 ms) is only the copies. The ray tracer itself gets ~6 ms slower with OIDN running, the two sharing the GPU. How the 61 ms split between OIDN's network and the copies through host memory (33 MB per image at 1920x1080 in RGBA floats: three out and one back every frame, plus OIDN's own uploads to the GPU) isn't measured.

So on the Mac the denoiser works, and the image is what the DoD asked for, but the Mac won't run in real time with it. The 33 ms budget is for the RTX (5.2b, CUDA with Vulkan memory imported, no host copies) with `RayQuery` (5.5).

## Left, and next

- **Copies on the Mac**: the `MTLBuffer` behind a Vulkan buffer (MoltenVK's `VK_EXT_metal_objects`) would avoid the host round trip. Not needed for the DoD; worth it only to tell how much of the 61 ms is copies.
- **Windows** (5.2b): CUDA, Vulkan memory exported as an NT handle and imported by OIDN, semaphores shared; the RTX's cost against 33 ms.
- **Release notices**: OIDN and TBB (Apache 2.0) in `tools/release/make_release.py`'s `THIRD_PARTY_NOTICES.txt`.
- **Temporal stability** (5.6): OIDN's `RT` filter works one frame at a time and flickers in motion at 1 sample without a reprojected history.

## Who wrote what

- **The user**: the decision for OIDN (over a hand-written SVGF-like filter), the first `DenoisePass` (constructor, OIDN's device and filter, the buffers' shape), the guides in the shader (both versions, glass included), the tests, captures and benchmarks on the Mac and the Legion.
- **Claude**: the dependency (CMake, the libraries next to the executable, gram's copy, the Linux rpath), `DenoisePass`'s rewrite (slots, async with `BufferRef`, the panel, the settings in benchmarks, CPU-only off), `VulkanBuffer::Mapping`'s move assignment and `Data()`, the frame count passed to the ray tracer, Take Picture with Accumulate disabled.

As the plan says: the spatial filter is a library, so the article says "integrated", not "wrote".
